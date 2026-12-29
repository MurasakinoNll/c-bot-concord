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
/* +gpt talks to a llama-server on this machine (see deploy/). both can be
 * overridden with "local_url" / "local_model" in settings.json */
#define GPT_DEFAULT_URL "http://127.0.0.1:8081/v1/chat/completions"
#define GPT_DEFAULT_MODEL "qwen3-1.7b"
#define GPT_MAX_TOKENS 512
/* cpu inference is slow; this covers one whole reply */
#define GPT_LOCAL_TIMEOUT_SECS 180L
#define GPT_TICK_MS 250
/* discord shows "typing" for 10s per trigger */
#define GPT_TYPING_TICKS (8000 / GPT_TICK_MS)
/* prompts waiting or running. the model answers one at a time */
#define GPT_QUEUE_MAX 5
/* history replayed to the local model, in bytes. a token is at least one byte,
 * so this + GPT_COMPOSED_MAX + GPT_MAX_TOKENS always fits an 8192 context */
#define GPT_HISTORY_BYTES 4000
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

static char *g_url = NULL;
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

/* longest prefix of s that is <= max bytes and doesn't split a utf-8 character.
 * half a character makes the json invalid and the request gets rejected */
static size_t utf8_cut(const char *s, size_t max) {
  size_t n = strnlen(s, max + 1);
  if (n <= max)
    return n;
  n = max;
  while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80)
    n--;
  return n;
}

/* string value of key, or fallback if it's missing/empty. caller owns it */
static char *settings_str(cJSON *root, const char *key, const char *fallback) {
  cJSON *v = cJSON_GetObjectItem(root, key);
  if (cJSON_IsString(v) && v->valuestring && *v->valuestring)
    return strdup(v->valuestring);
  return fallback ? strdup(fallback) : NULL;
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

  /* +gpt needs no key, so it works without a settings.json */
  g_url = strdup(GPT_DEFAULT_URL);
  g_model = strdup(GPT_DEFAULT_MODEL);

  FILE *fp = fopen(GPT_SETTINGS_PATH, "rb");
  if (!fp) {
    log_warn("gpt: %s not found, +gpt1 will be disabled", GPT_SETTINGS_PATH);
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

  free(g_url);
  free(g_model);
  g_url = settings_str(root, "local_url", GPT_DEFAULT_URL);
  g_model = settings_str(root, "local_model", GPT_DEFAULT_MODEL);
  g_anthropic_key = settings_str(root, "anthropic_api_key", NULL);
  g_anthropic_model = settings_str(root, "anthropic_model", GPT1_DEFAULT_MODEL);

  cJSON_Delete(root);

  log_info("gpt: model=%s at %s", g_model, g_url);
  if (g_anthropic_key)
    log_info("gpt1: ready, model=%s", g_anthropic_model);
}

static void gpt_say(struct discord *client, u64snowflake channel_id,
                    const char *text) {
  struct discord_create_message params = {.content = (char *)text};
  discord_create_message(client, channel_id, &params, NULL);
}

static void gpt_send_chunked(struct discord *client, u64snowflake channel_id,
                             const char *text) {
  size_t len = strlen(text);
  size_t pos = 0;

  while (pos < len) {
    size_t remaining = len - pos;
    size_t take = utf8_cut(text + pos, GPT_DISCORD_MAX);
    size_t cut = take;

    /* prefer breaking on a newline so code blocks/paragraphs survive */
    if (take < remaining) {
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

    /* empty parse list: text written by a model must never ping anyone, or
     * "+gpt say @everyone" is a mass ping with the bot's permissions */
    struct discord_create_message params = {
        .content = block,
        .allowed_mentions =
            &(struct discord_allowed_mention){.parse = &(struct strings){0}},
    };
    discord_create_message(client, channel_id, &params, NULL);

    free(block);
    pos += cut;
  }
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

/* one {"role":..,"content":..} message. there's no author field, so a speaker
 * is carried as a "name: text" prefix */
static cJSON *gpt_make_msg(const char *role, const char *who,
                           const char *text) {
  cJSON *msg = cJSON_CreateObject();
  cJSON_AddStringToObject(msg, "role", role);
  size_t need = (who ? strlen(who) : 0) + strlen(text) + 3;
  char *labeled = (who && *who) ? malloc(need) : NULL;
  if (labeled)
    snprintf(labeled, need, "%s: %s", who, text);
  cJSON_AddStringToObject(msg, "content", labeled ? labeled : text);
  free(labeled);
  return msg;
}

/* openai-style chat body. the server is stateless, so the recent channel
 * conversation is replayed every time */
static char *gpt_build_body(u64snowflake channel_id, const char *author,
                            const char *prompt) {
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return NULL;

  cJSON_AddStringToObject(root, "model", g_model);
  cJSON_AddNumberToObject(root, "max_tokens", GPT_MAX_TOKENS);
  /* sampling values qwen recommends for qwen3 with thinking off */
  cJSON_AddNumberToObject(root, "temperature", 0.7);
  cJSON_AddNumberToObject(root, "top_p", 0.8);
  cJSON_AddNumberToObject(root, "top_k", 20);
  cJSON_AddNumberToObject(root, "min_p", 0);
  cJSON_AddNumberToObject(root, "presence_penalty", 1.5);
  /* thinking is on by default and multiplies the reply time on a cpu */
  cJSON *kwargs = cJSON_AddObjectToObject(root, "chat_template_kwargs");
  cJSON_AddBoolToObject(kwargs, "enable_thinking", false);

  cJSON *messages = cJSON_AddArrayToObject(root, "messages");
  cJSON_AddItemToArray(
      messages,
      gpt_make_msg("system", NULL,
                   "You are a bot in a shared Discord channel. Keep replies "
                   "short. User messages start with the speaker's username, "
                   "and may quote a message they replied to in square "
                   "brackets. Do not start your replies with a name."));

  /* walk newest to oldest until the budget runs out, inserting each row right
   * after the system message so they end up in order */
  sqlite3_stmt *stmt;
  sqlite3_prepare_v2(customcom_get_db(),
                     "SELECT role, author, content FROM gpt_history "
                     "WHERE channel_id = ? ORDER BY id DESC LIMIT ?",
                     -1, &stmt, NULL);
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)channel_id);
  sqlite3_bind_int(stmt, 2, GPT_HISTORY_ROWS);
  size_t used = 0;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *role = (const char *)sqlite3_column_text(stmt, 0);
    const char *who = (const char *)sqlite3_column_text(stmt, 1);
    const char *text = (const char *)sqlite3_column_text(stmt, 2);
    if (!role || !text)
      continue;
    used += strlen(text) + (who ? strlen(who) : 0);
    if (used > GPT_HISTORY_BYTES)
      break;
    bool is_user = strcmp(role, "user") == 0;
    cJSON_InsertItemInArray(
        messages, 1,
        gpt_make_msg(is_user ? "user" : "assistant", is_user ? who : NULL,
                     text));
  }
  sqlite3_finalize(stmt);

  /* the cut can land between a prompt and its reply, drop the lone reply */
  cJSON *oldest =
      cJSON_GetObjectItem(cJSON_GetArrayItem(messages, 1), "role");
  if (oldest && strcmp(oldest->valuestring, "assistant") == 0)
    cJSON_DeleteItemFromArray(messages, 1);

  cJSON_AddItemToArray(messages, gpt_make_msg("user", author, prompt));

  char *body = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return body;
}

/* ---- +gpt request queue --------------------------------------------------
 * a reply takes many seconds on a cpu, and blocking that long stops the gateway
 * heartbeat and drops the bot offline. so the request is driven by a non
 * blocking curl multi handle from a timer, like +exec does with its pty.
 * everything here runs on the main thread, no locking needed. */
struct gpt_job {
  u64snowflake channel_id;
  u64snowflake user_id;
  char *author; /* nullable */
  char *prompt;
  bool forget; /* +gptnuke ran while this was generating, don't record it */
};

/* g_jobs[0] is the one being answered whenever g_easy is set */
static struct gpt_job g_jobs[GPT_QUEUE_MAX];
static int g_job_count = 0;
static unsigned g_timer_id = 0;
static int g_ticks = 0;

static CURLM *g_multi = NULL;
static CURL *g_easy = NULL;
static struct curl_slist *g_headers = NULL;
static char *g_body = NULL;
static struct growbuf g_reply = {0};

static bool gpt_request_start(const struct gpt_job *job) {
  if (!g_multi && !(g_multi = curl_multi_init()))
    return false;
  if (!(g_body = gpt_build_body(job->channel_id, job->author, job->prompt)))
    return false;
  if (!(g_easy = curl_easy_init())) {
    free(g_body);
    g_body = NULL;
    return false;
  }
  g_headers = curl_slist_append(NULL, "Content-Type: application/json");
  curl_easy_setopt(g_easy, CURLOPT_URL, g_url);
  curl_easy_setopt(g_easy, CURLOPT_POSTFIELDS, g_body);
  curl_easy_setopt(g_easy, CURLOPT_HTTPHEADER, g_headers);
  curl_easy_setopt(g_easy, CURLOPT_WRITEFUNCTION, gpt_write_cb);
  curl_easy_setopt(g_easy, CURLOPT_WRITEDATA, &g_reply);
  curl_easy_setopt(g_easy, CURLOPT_USERAGENT, "cfbot/1.0");
  curl_easy_setopt(g_easy, CURLOPT_TIMEOUT, GPT_LOCAL_TIMEOUT_SECS);
  curl_easy_setopt(g_easy, CURLOPT_NOSIGNAL, 1L);
  curl_multi_add_handle(g_multi, g_easy);
  return true;
}

static void gpt_request_free(void) {
  curl_multi_remove_handle(g_multi, g_easy);
  curl_easy_cleanup(g_easy);
  g_easy = NULL;
  curl_slist_free_all(g_headers);
  g_headers = NULL;
  free(g_body);
  g_body = NULL;
  free(g_reply.data);
  g_reply = (struct growbuf){0};
}

static void gpt_job_pop(void) {
  free(g_jobs[0].author);
  free(g_jobs[0].prompt);
  g_job_count--;
  memmove(&g_jobs[0], &g_jobs[1], (size_t)g_job_count * sizeof g_jobs[0]);
}

static void gpt_request_finish(struct discord *client,
                               const struct gpt_job *job, CURLcode res) {
  char buf[512];
  if (res != CURLE_OK) {
    log_error("gpt: %s: %s", g_url, curl_easy_strerror(res));
    snprintf(buf, sizeof buf, "local model unavailable: %s",
             curl_easy_strerror(res));
    gpt_say(client, job->channel_id, buf);
    return;
  }

  cJSON *root = g_reply.data ? cJSON_Parse(g_reply.data) : NULL;
  if (!root) {
    gpt_say(client, job->channel_id, "couldn't parse the model's response");
    return;
  }

  /* choices[0].message.content */
  cJSON *choice = cJSON_GetArrayItem(cJSON_GetObjectItem(root, "choices"), 0);
  cJSON *content =
      cJSON_GetObjectItem(cJSON_GetObjectItem(choice, "message"), "content");
  cJSON *emsg =
      cJSON_GetObjectItem(cJSON_GetObjectItem(root, "error"), "message");

  if (cJSON_IsString(content) && *content->valuestring) {
    /* only recorded on success, so a failed request doesn't leave a user turn
     * with no reply after it */
    if (!job->forget) {
      gpt_history_add(job->channel_id, "user", job->author, job->prompt);
      gpt_history_add(job->channel_id, "model", NULL, content->valuestring);
      gpt_history_trim(job->channel_id);
    }
    gpt_send_chunked(client, job->channel_id, content->valuestring);
  } else {
    snprintf(buf, sizeof buf, "model error: %.400s",
             cJSON_IsString(emsg) ? emsg->valuestring : "empty response");
    gpt_say(client, job->channel_id, buf);
  }
  cJSON_Delete(root);
}

static void gpt_tick(struct discord *client, struct discord_timer *timer) {
  (void)timer;

  if (!g_easy) {
    if (g_job_count == 0) {
      discord_timer_cancel_and_delete(client, g_timer_id);
      g_timer_id = 0;
      return;
    }
    if (!gpt_request_start(&g_jobs[0])) {
      gpt_say(client, g_jobs[0].channel_id, "couldn't start the request");
      gpt_job_pop();
      return;
    }
    g_ticks = 0;
  }

  if (g_ticks++ % GPT_TYPING_TICKS == 0)
    discord_trigger_typing_indicator(client, g_jobs[0].channel_id, NULL);

  int running = 0, left = 0;
  curl_multi_perform(g_multi, &running);
  CURLMsg *msg = curl_multi_info_read(g_multi, &left);
  if (!msg || msg->msg != CURLMSG_DONE)
    return;

  gpt_request_finish(client, &g_jobs[0], msg->data.result);
  gpt_request_free();
  gpt_job_pop();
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

  /* a reply being generated right now would write itself back afterwards */
  if (g_easy && g_jobs[0].channel_id == event->channel_id)
    g_jobs[0].forget = true;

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
             refname, (int)utf8_cut(ref->content, GPT_REPLY_MAX), ref->content,
             event->content);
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
             refname, (int)utf8_cut(ref->content, GPT_REPLY_MAX), ref->content,
             event->content);
    prompt = composed;
  }

  for (int i = 0; i < g_job_count; i++) {
    if (g_jobs[i].user_id == event->author->id) {
      gpt_say(client, event->channel_id, "still working on your last prompt");
      return;
    }
  }

  if (g_job_count == GPT_QUEUE_MAX) {
    gpt_say(client, event->channel_id, "too many prompts queued, try later");
    return;
  }

  struct gpt_job job = {
      .channel_id = event->channel_id,
      .user_id = event->author->id,
      .author = author ? strdup(author) : NULL,
      .prompt = strdup(prompt),
  };
  if (!job.prompt) {
    free(job.author);
    return;
  }
  g_jobs[g_job_count++] = job;

  if (!g_timer_id)
    g_timer_id =
        discord_timer_interval(client, &gpt_tick, NULL, NULL, 0, GPT_TICK_MS, -1);
}
