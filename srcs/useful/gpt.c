#include "useful/gpt.h"
#include "customcom/customcom.h"
#include <concord/log.h>
#include <curl/curl.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <useful/cJSON.h>

#define GPT_SETTINGS_PATH "settings.json"
#define GPT_ENDPOINT_FMT                                                       \
  "https://generativelanguage.googleapis.com/v1beta/models/%s:generateContent"
#define GPT_DEFAULT_MODEL "gemini-3.1-flash-lite"
#define GPT1_ENDPOINT "https://api.anthropic.com/v1/messages"
#define GPT1_DEFAULT_MODEL "claude-sonnet-5-5"
#define GPT1_VERSION "anthropic-version: 2023-06-01"
#define GPT1_MAX_TOKENS 2048
/* +gpt1 is metered, not free tier -- single owner only */
#define GPT1_OWNER_ID 821998767652995083ULL
#define GPT_TIMEOUT_SECS 25L
#define GPT_MAX_PROMPT 1500
#define GPT_DISCORD_MAX 1900
/* rows (not exchanges) of history replayed per request -- one exchange is two
 * rows, so 20 is the last 10 back-and-forths in a channel */
#define GPT_HISTORY_ROWS 20
/* max chars quoted from a replied-to message */
#define GPT_REPLY_MAX 500
/* prompt + quoted reply + name + framing */
#define GPT_COMPOSED_MAX 2304

static char *g_api_key = NULL;
static char *g_model = NULL;
static char *g_anthropic_key = NULL;
static char *g_anthropic_model = NULL;

struct growbuf {
  char *data;
  size_t size;
};

static size_t gpt_write_cb(void *ptr, size_t size, size_t nmemb,
                           void *userdata) {
  struct growbuf *g = userdata;
  size_t total = size * nmemb;
  char *tmp = realloc(g->data, g->size + total + 1);
  if (!tmp)
    return 0;
  g->data = tmp;
  memcpy(g->data + g->size, ptr, total);
  g->size += total;
  g->data[g->size] = '\0';
  return total;
}

void gpt_init(void) {
  /* history lives in the same db as everything else. created regardless of
   * whether the api key loads, so +gptnuke never hits a missing table. */
  sqlite3_exec(customcom_get_db(),
               "CREATE TABLE IF NOT EXISTS gpt_history ("
               "id INTEGER PRIMARY KEY AUTOINCREMENT, "
               "channel_id INTEGER NOT NULL, "
               "role TEXT NOT NULL, author TEXT, content TEXT NOT NULL);",
               NULL, NULL, NULL);
  /* no-op once the column exists; migrates tables made before authors */
  sqlite3_exec(customcom_get_db(),
               "ALTER TABLE gpt_history ADD COLUMN author TEXT;", NULL, NULL,
               NULL);
  sqlite3_exec(customcom_get_db(),
               "CREATE INDEX IF NOT EXISTS gpt_history_chan "
               "ON gpt_history(channel_id, id);",
               NULL, NULL, NULL);

  FILE *fp = fopen(GPT_SETTINGS_PATH, "rb");
  if (!fp) {
    log_warn("gpt: %s not found, +gpt will be disabled", GPT_SETTINGS_PATH);
    return;
  }

  fseek(fp, 0, SEEK_END);
  long len = ftell(fp);
  rewind(fp);
  if (len <= 0) {
    fclose(fp);
    log_warn("gpt: %s is empty", GPT_SETTINGS_PATH);
    return;
  }

  char *raw = malloc((size_t)len + 1);
  if (!raw) {
    fclose(fp);
    return;
  }
  size_t got = fread(raw, 1, (size_t)len, fp);
  raw[got] = '\0';
  fclose(fp);

  cJSON *root = cJSON_Parse(raw);
  free(raw);
  if (!root) {
    log_error("gpt: %s is not valid json", GPT_SETTINGS_PATH);
    return;
  }

  cJSON *key = cJSON_GetObjectItem(root, "gemini_api_key");
  if (cJSON_IsString(key) && key->valuestring && *key->valuestring) {
    g_api_key = strdup(key->valuestring);
  } else {
    log_error("gpt: no \"gemini_api_key\" in %s", GPT_SETTINGS_PATH);
  }

  cJSON *model = cJSON_GetObjectItem(root, "gemini_model");
  g_model = strdup(
      (cJSON_IsString(model) && model->valuestring && *model->valuestring)
          ? model->valuestring
          : GPT_DEFAULT_MODEL);

  cJSON *akey = cJSON_GetObjectItem(root, "anthropic_api_key");
  if (cJSON_IsString(akey) && akey->valuestring && *akey->valuestring)
    g_anthropic_key = strdup(akey->valuestring);

  cJSON *amodel = cJSON_GetObjectItem(root, "anthropic_model");
  g_anthropic_model = strdup(
      (cJSON_IsString(amodel) && amodel->valuestring && *amodel->valuestring)
          ? amodel->valuestring
          : GPT1_DEFAULT_MODEL);

  cJSON_Delete(root);

  if (g_api_key)
    log_info("gpt: ready, model=%s", g_model);
  if (g_anthropic_key)
    log_info("gpt1: ready, model=%s", g_anthropic_model);
}

static void gpt_send_chunked(struct discord *client, u64snowflake channel_id,
                             const char *text) {
  size_t len = strlen(text);
  size_t pos = 0;

  while (pos < len) {
    size_t remaining = len - pos;
    size_t take = remaining > GPT_DISCORD_MAX ? GPT_DISCORD_MAX : remaining;
    size_t cut = take;

    /* prefer breaking on a newline so code blocks/paragraphs survive */
    if (take == GPT_DISCORD_MAX) {
      for (size_t i = take; i > 0; i--) {
        if (text[pos + i - 1] == '\n') {
          cut = i;
          break;
        }
      }
    }

    char *block = malloc(cut + 1);
    if (!block)
      return;
    memcpy(block, text + pos, cut);
    block[cut] = '\0';

    struct discord_create_message params = {.content = block};
    discord_create_message(client, channel_id, &params, NULL);

    free(block);
    pos += cut;
  }
}

/* appends {"role":..,"parts":[{"text":..}]} to a contents array */
static void gpt_append_turn(cJSON *contents, const char *role,
                            const char *text) {
  cJSON *turn = cJSON_CreateObject();
  cJSON_AddStringToObject(turn, "role", role);
  cJSON *parts = cJSON_AddArrayToObject(turn, "parts");
  cJSON *part = cJSON_CreateObject();
  cJSON_AddStringToObject(part, "text", text);
  cJSON_AddItemToArray(parts, part);
  cJSON_AddItemToArray(contents, turn);
}

static void gpt_history_add(u64snowflake channel_id, const char *role,
                            const char *author, const char *text) {
  sqlite3_stmt *stmt;
  sqlite3_prepare_v2(customcom_get_db(),
                     "INSERT INTO gpt_history (channel_id, role, author, "
                     "content) VALUES (?, ?, ?, ?)",
                     -1, &stmt, NULL);
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)channel_id);
  sqlite3_bind_text(stmt, 2, role, -1, SQLITE_STATIC);
  if (author)
    sqlite3_bind_text(stmt, 3, author, -1, SQLITE_STATIC);
  else
    sqlite3_bind_null(stmt, 3);
  sqlite3_bind_text(stmt, 4, text, -1, SQLITE_STATIC);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);
}

/* gemini has no per-message author field -- roles are only user/model -- so a
 * speaker is carried as a "name: text" prefix inside the turn itself */
static void gpt_append_named(cJSON *contents, const char *role,
                             const char *author, const char *text) {
  if (strcmp(role, "user") != 0 || !author || !*author) {
    gpt_append_turn(contents, role, text);
    return;
  }
  size_t need = strlen(author) + strlen(text) + 4;
  char *labeled = malloc(need);
  if (!labeled) {
    gpt_append_turn(contents, role, text);
    return;
  }
  snprintf(labeled, need, "%s: %s", author, text);
  gpt_append_turn(contents, role, labeled);
  free(labeled);
}

/* drop everything older than the newest GPT_HISTORY_ROWS for this channel */
static void gpt_history_trim(u64snowflake channel_id) {
  sqlite3_stmt *stmt;
  sqlite3_prepare_v2(customcom_get_db(),
                     "DELETE FROM gpt_history WHERE channel_id = ? AND id NOT "
                     "IN (SELECT id FROM gpt_history WHERE channel_id = ? "
                     "ORDER BY id DESC LIMIT ?)",
                     -1, &stmt, NULL);
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)channel_id);
  sqlite3_bind_int64(stmt, 2, (sqlite3_int64)channel_id);
  sqlite3_bind_int(stmt, 3, GPT_HISTORY_ROWS);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);
}

/* {"contents":[ ...prior turns..., {"role":"user","parts":[{"text":..}]} ]}
 * the api is stateless, so the whole channel conversation is replayed each
 * time. built with cJSON so everything is escaped properly. */
static char *gpt_build_body(u64snowflake channel_id, const char *author,
                            const char *prompt) {
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return NULL;

  /* tells the model what the "name:" prefixes mean */
  cJSON *sys = cJSON_AddObjectToObject(root, "systemInstruction");
  cJSON *sysparts = cJSON_AddArrayToObject(sys, "parts");
  cJSON *syspart = cJSON_CreateObject();
  cJSON_AddStringToObject(
      syspart, "text",
      "You are a bot in a shared Discord channel. User turns are prefixed "
      "with the speaker's username, and several different people may be "
      "talking to you in the same conversation. A turn may also quote a "
      "message the speaker replied to, in square brackets. Do not prefix "
      "your own replies with a name.");
  cJSON_AddItemToArray(sysparts, syspart);

  cJSON *contents = cJSON_AddArrayToObject(root, "contents");

  /* newest N rows, replayed oldest-first so the turns stay in order */
  sqlite3_stmt *stmt;
  sqlite3_prepare_v2(customcom_get_db(),
                     "SELECT role, author, content FROM (SELECT id, role, "
                     "author, content FROM gpt_history WHERE channel_id = ? "
                     "ORDER BY id DESC LIMIT ?) ORDER BY id ASC",
                     -1, &stmt, NULL);
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)channel_id);
  sqlite3_bind_int(stmt, 2, GPT_HISTORY_ROWS);
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *role = (const char *)sqlite3_column_text(stmt, 0);
    const char *who = (const char *)sqlite3_column_text(stmt, 1);
    const char *text = (const char *)sqlite3_column_text(stmt, 2);
    if (role && text)
      gpt_append_named(contents, role, who, text);
  }
  sqlite3_finalize(stmt);

  gpt_append_named(contents, "user", author, prompt);

  char *body = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return body;
}

void gpt_nuke_command(struct discord *client,
                      const struct discord_message *event) {
  if (event->author->bot)
    return;
  if (event->author->id == 1255503080842330264)
    return;

  sqlite3_stmt *stmt;
  sqlite3_prepare_v2(customcom_get_db(),
                     "DELETE FROM gpt_history WHERE channel_id = ?", -1, &stmt,
                     NULL);
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)event->channel_id);
  sqlite3_step(stmt);
  int wiped = sqlite3_changes(customcom_get_db());
  sqlite3_finalize(stmt);

  char buf[96];
  snprintf(buf, sizeof buf, "wiped %d line(s) of gpt history in this channel",
           wiped);
  struct discord_create_message reply = {.content = buf};
  discord_create_message(client, event->channel_id, &reply, NULL);
}

/* anthropic messages api: flat [{"role":..,"content":"text"}], assistant
 * instead of model, system prompt as a top level field, max_tokens required.
 * history rows are shared with +gpt, so the two see the same conversation. */
static char *gpt1_build_body(u64snowflake channel_id, const char *author,
                             const char *prompt) {
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return NULL;

  cJSON_AddStringToObject(root, "model", g_anthropic_model);
  cJSON_AddNumberToObject(root, "max_tokens", GPT1_MAX_TOKENS);
  cJSON_AddStringToObject(
      root, "system",
      "You are a bot in a shared Discord channel. User turns are prefixed "
      "with the speaker's username, and several different people may be "
      "talking to you in the same conversation. A turn may also quote a "
      "message the speaker replied to, in square brackets. Do not prefix "
      "your own replies with a name.");

  cJSON *messages = cJSON_AddArrayToObject(root, "messages");

  sqlite3_stmt *stmt;
  sqlite3_prepare_v2(customcom_get_db(),
                     "SELECT role, author, content FROM (SELECT id, role, "
                     "author, content FROM gpt_history WHERE channel_id = ? "
                     "ORDER BY id DESC LIMIT ?) ORDER BY id ASC",
                     -1, &stmt, NULL);
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)channel_id);
  sqlite3_bind_int(stmt, 2, GPT_HISTORY_ROWS);
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *role = (const char *)sqlite3_column_text(stmt, 0);
    const char *who = (const char *)sqlite3_column_text(stmt, 1);
    const char *text = (const char *)sqlite3_column_text(stmt, 2);
    if (!role || !text)
      continue;

    bool is_user = (strcmp(role, "user") == 0);
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", is_user ? "user" : "assistant");

    if (is_user && who && *who) {
      size_t need = strlen(who) + strlen(text) + 4;
      char *labeled = malloc(need);
      if (labeled) {
        snprintf(labeled, need, "%s: %s", who, text);
        cJSON_AddStringToObject(msg, "content", labeled);
        free(labeled);
      } else {
        cJSON_AddStringToObject(msg, "content", text);
      }
    } else {
      cJSON_AddStringToObject(msg, "content", text);
    }
    cJSON_AddItemToArray(messages, msg);
  }
  sqlite3_finalize(stmt);

  cJSON *msg = cJSON_CreateObject();
  cJSON_AddStringToObject(msg, "role", "user");
  if (author && *author) {
    size_t need = strlen(author) + strlen(prompt) + 4;
    char *labeled = malloc(need);
    if (labeled) {
      snprintf(labeled, need, "%s: %s", author, prompt);
      cJSON_AddStringToObject(msg, "content", labeled);
      free(labeled);
    } else {
      cJSON_AddStringToObject(msg, "content", prompt);
    }
  } else {
    cJSON_AddStringToObject(msg, "content", prompt);
  }
  cJSON_AddItemToArray(messages, msg);

  char *body = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return body;
}

void gpt1_command(struct discord *client, const struct discord_message *event) {
  if (event->author->bot)
    return;
  if (event->author->id != GPT1_OWNER_ID)
    return;

  if (!g_anthropic_key) {
    struct discord_create_message reply = {
        .content = "gpt1 is not configured (no anthropic_api_key in "
                   "settings.json)"};
    discord_create_message(client, event->channel_id, &reply, NULL);
    return;
  }

  if (!event->content || !*event->content) {
    struct discord_create_message reply = {.content = "usage: +gpt1 <prompt>"};
    discord_create_message(client, event->channel_id, &reply, NULL);
    return;
  }

  if (strlen(event->content) > GPT_MAX_PROMPT) {
    struct discord_create_message reply = {.content = "prompt too long"};
    discord_create_message(client, event->channel_id, &reply, NULL);
    return;
  }

  const char *author = (event->author && event->author->username)
                           ? event->author->username
                           : NULL;

  char composed[GPT_COMPOSED_MAX];
  const char *prompt = event->content;
  const struct discord_message *ref = event->referenced_message;
  if (ref && ref->content && *ref->content) {
    const char *refname = (ref->author && ref->author->username)
                              ? ref->author->username
                              : "someone";
    snprintf(composed, sizeof composed, "[replying to %s: \"%.*s\"]\n%s",
             refname, GPT_REPLY_MAX, ref->content, event->content);
    prompt = composed;
  }

  char *body = gpt1_build_body(event->channel_id, author, prompt);
  if (!body)
    return;

  CURL *curl = curl_easy_init();
  if (!curl) {
    free(body);
    return;
  }

  char keyhdr[256];
  snprintf(keyhdr, sizeof keyhdr, "x-api-key: %s", g_anthropic_key);

  struct curl_slist *headers = NULL;
  headers = curl_slist_append(headers, "Content-Type: application/json");
  headers = curl_slist_append(headers, GPT1_VERSION);
  headers = curl_slist_append(headers, keyhdr);

  struct growbuf g = {0};
  curl_easy_setopt(curl, CURLOPT_URL, GPT1_ENDPOINT);
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, gpt_write_cb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &g);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "cfbot/1.0");
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, GPT_TIMEOUT_SECS);

  CURLcode res = curl_easy_perform(curl);
  long http_code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  free(body);

  if (res != CURLE_OK || !g.data) {
    char buf[128];
    snprintf(buf, sizeof buf, "request failed: %s", curl_easy_strerror(res));
    struct discord_create_message reply = {.content = buf};
    discord_create_message(client, event->channel_id, &reply, NULL);
    free(g.data);
    return;
  }

  cJSON *root = cJSON_Parse(g.data);
  free(g.data);
  if (!root) {
    struct discord_create_message reply = {
        .content = "couldn't parse the api response"};
    discord_create_message(client, event->channel_id, &reply, NULL);
    return;
  }

  cJSON *err = cJSON_GetObjectItem(root, "error");
  if (err) {
    cJSON *emsg = cJSON_GetObjectItem(err, "message");
    char buf[512];
    snprintf(buf, sizeof buf, "api error (%ld): %s", http_code,
             (cJSON_IsString(emsg) && emsg->valuestring) ? emsg->valuestring
                                                         : "unknown");
    struct discord_create_message reply = {.content = buf};
    discord_create_message(client, event->channel_id, &reply, NULL);
    cJSON_Delete(root);
    return;
  }

  /* content is an array of blocks; take the first text one */
  cJSON *blocks = cJSON_GetObjectItem(root, "content");
  const char *answer = NULL;
  if (cJSON_IsArray(blocks)) {
    cJSON *b = NULL;
    cJSON_ArrayForEach(b, blocks) {
      cJSON *type = cJSON_GetObjectItem(b, "type");
      if (cJSON_IsString(type) && strcmp(type->valuestring, "text") == 0) {
        cJSON *t = cJSON_GetObjectItem(b, "text");
        if (cJSON_IsString(t) && t->valuestring && *t->valuestring) {
          answer = t->valuestring;
          break;
        }
      }
    }
  }

  if (!answer) {
    cJSON *sr = cJSON_GetObjectItem(root, "stop_reason");
    char buf[256];
    snprintf(buf, sizeof buf, "empty response (%s)",
             (cJSON_IsString(sr) && sr->valuestring) ? sr->valuestring
                                                     : "unknown reason");
    struct discord_create_message reply = {.content = buf};
    discord_create_message(client, event->channel_id, &reply, NULL);
    cJSON_Delete(root);
    return;
  }

  gpt_history_add(event->channel_id, "user", author, prompt);
  gpt_history_add(event->channel_id, "model", NULL, answer);
  gpt_history_trim(event->channel_id);

  gpt_send_chunked(client, event->channel_id, answer);
  cJSON_Delete(root);
}

void gpt_command(struct discord *client, const struct discord_message *event) {
  if (event->author->bot)
    return;
  if (event->author->id == 1255503080842330264)
    return;

  if (!g_api_key) {
    struct discord_create_message reply = {
        .content = "gpt is not configured (missing settings.json)"};
    discord_create_message(client, event->channel_id, &reply, NULL);
    return;
  }

  if (!event->content || !*event->content) {
    struct discord_create_message reply = {.content = "usage: +gpt <prompt>"};
    discord_create_message(client, event->channel_id, &reply, NULL);
    return;
  }

  if (strlen(event->content) > GPT_MAX_PROMPT) {
    struct discord_create_message reply = {.content = "prompt too long"};
    discord_create_message(client, event->channel_id, &reply, NULL);
    return;
  }

  const char *author =
      (event->author && event->author->username) ? event->author->username : NULL;

  /* when the command is a reply, fold the replied-to message into the prompt
   * so it becomes part of this turn (and of the stored history) */
  char composed[GPT_COMPOSED_MAX];
  const char *prompt = event->content;
  const struct discord_message *ref = event->referenced_message;
  if (ref && ref->content && *ref->content) {
    const char *refname =
        (ref->author && ref->author->username) ? ref->author->username
                                               : "someone";
    snprintf(composed, sizeof composed, "[replying to %s: \"%.*s\"]\n%s",
             refname, GPT_REPLY_MAX, ref->content, event->content);
    prompt = composed;
  }

  char *body = gpt_build_body(event->channel_id, author, prompt);
  if (!body)
    return;

  CURL *curl = curl_easy_init();
  if (!curl) {
    free(body);
    return;
  }

  char url[512];
  snprintf(url, sizeof url, GPT_ENDPOINT_FMT, g_model);

  /* key goes in a header, not the query string, so it stays out of logs */
  char keyhdr[256];
  snprintf(keyhdr, sizeof keyhdr, "x-goog-api-key: %s", g_api_key);

  struct curl_slist *headers = NULL;
  headers = curl_slist_append(headers, "Content-Type: application/json");
  headers = curl_slist_append(headers, keyhdr);

  struct growbuf g = {0};
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, gpt_write_cb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &g);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "cfbot/1.0");
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, GPT_TIMEOUT_SECS);

  CURLcode res = curl_easy_perform(curl);
  long http_code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  free(body);

  if (res != CURLE_OK || !g.data) {
    char buf[128];
    snprintf(buf, sizeof buf, "request failed: %s", curl_easy_strerror(res));
    struct discord_create_message reply = {.content = buf};
    discord_create_message(client, event->channel_id, &reply, NULL);
    free(g.data);
    return;
  }

  cJSON *root = cJSON_Parse(g.data);
  free(g.data);
  if (!root) {
    struct discord_create_message reply = {
        .content = "couldn't parse the api response"};
    discord_create_message(client, event->channel_id, &reply, NULL);
    return;
  }

  /* gemini reports failures as {"error":{"message":...}} */
  cJSON *err = cJSON_GetObjectItem(root, "error");
  if (err) {
    cJSON *emsg = cJSON_GetObjectItem(err, "message");
    char buf[512];
    snprintf(buf, sizeof buf, "api error (%ld): %s", http_code,
             (cJSON_IsString(emsg) && emsg->valuestring) ? emsg->valuestring
                                                         : "unknown");
    struct discord_create_message reply = {.content = buf};
    discord_create_message(client, event->channel_id, &reply, NULL);
    cJSON_Delete(root);
    return;
  }

  /* candidates[0].content.parts[0].text */
  cJSON *cands = cJSON_GetObjectItem(root, "candidates");
  cJSON *cand = cJSON_IsArray(cands) ? cJSON_GetArrayItem(cands, 0) : NULL;

  if (!cand) {
    /* prompt blocked by safety filters -> no candidates at all */
    cJSON *fb = cJSON_GetObjectItem(root, "promptFeedback");
    cJSON *reason = fb ? cJSON_GetObjectItem(fb, "blockReason") : NULL;
    char buf[256];
    snprintf(buf, sizeof buf, "no response (%s)",
             (cJSON_IsString(reason) && reason->valuestring)
                 ? reason->valuestring
                 : "blocked or empty");
    struct discord_create_message reply = {.content = buf};
    discord_create_message(client, event->channel_id, &reply, NULL);
    cJSON_Delete(root);
    return;
  }

  cJSON *content = cJSON_GetObjectItem(cand, "content");
  cJSON *parts = content ? cJSON_GetObjectItem(content, "parts") : NULL;
  cJSON *part = cJSON_IsArray(parts) ? cJSON_GetArrayItem(parts, 0) : NULL;
  cJSON *text = part ? cJSON_GetObjectItem(part, "text") : NULL;

  if (!cJSON_IsString(text) || !text->valuestring || !*text->valuestring) {
    /* a candidate with no text usually means it hit a finishReason */
    cJSON *fr = cJSON_GetObjectItem(cand, "finishReason");
    char buf[256];
    snprintf(buf, sizeof buf, "empty response (%s)",
             (cJSON_IsString(fr) && fr->valuestring) ? fr->valuestring
                                                     : "unknown reason");
    struct discord_create_message reply = {.content = buf};
    discord_create_message(client, event->channel_id, &reply, NULL);
    cJSON_Delete(root);
    return;
  }

  /* only recorded once the call actually succeeded, so a failed request
   * doesn't leave a dangling user turn with no reply after it */
  gpt_history_add(event->channel_id, "user", author, prompt);
  gpt_history_add(event->channel_id, "model", NULL, text->valuestring);
  gpt_history_trim(event->channel_id);

  gpt_send_chunked(client, event->channel_id, text->valuestring);
  cJSON_Delete(root);
}
