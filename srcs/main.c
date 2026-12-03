#include "core/channelutils.h"
#include "core/ticketsystem.h"
#include "customcom/customcom.h"
#include "misc/help.h"
#include "mod/mod.h"
#include "mod/msglimit.h"
#include "roleutil/roleutils.h"
#include "useful/gpt.h"
#include "useful/ping.h"
#include "useful/temp.h"
#include "useful/urban.h"
#include "utils/ptyshell.h"
#include "utils/serverport.h"
#include <concord/discord.h>
#include <concord/discord_codecs.h>
#include <concord/log.h>
#include <concord/types.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <time.h>

#define GUARDED(alias, fn)                                                     \
  static void alias##_guarded(struct discord *client,                          \
                              const struct discord_message *event) {           \
    if (msglimit_enforce(client, event))                                       \
      return;                                                                  \
    fn(client, event);                                                         \
  }

GUARDED(helper, helper)
GUARDED(ticketinit, ticketinit)
GUARDED(json_builder, json_builder)
GUARDED(ticketsweep_command, ticketsweep_command)
GUARDED(role_create, role_create)
GUARDED(role_delete, role_delete)
GUARDED(role_member_add, role_member_add)
GUARDED(role_member_remove, role_member_remove)
GUARDED(verify, verify)
GUARDED(cocverify, cocverify)
GUARDED(close_ticket, close_ticket)
GUARDED(cc_dispatch, cc_dispatch)

GUARDED(ban, ban)
GUARDED(mute, mute)
GUARDED(unban, unban)
GUARDED(unmute, unmute)
GUARDED(purge, purge)

GUARDED(dungeon, dungeon)
GUARDED(undungeon, undungeon)
GUARDED(harakdoor, harakdoor)
GUARDED(hell, hell)
GUARDED(urban_command, urban_command)
GUARDED(gpt_command, gpt_command)
GUARDED(gpt1_command, gpt1_command)
GUARDED(gpt_nuke_command, gpt_nuke_command)
GUARDED(temp_command, temp_command)
GUARDED(ping_command, ping_command)

GUARDED(ptystart_command, ptystart_command)
GUARDED(ptystop_command, ptystop_command)
GUARDED(exec_command, exec_command)
GUARDED(rolesync_command, rolesync_command)

static struct discord *g_client;

static void handle_sigint(int sig) {
  (void)sig;
  discord_shutdown(g_client);
}

u64snowflake g_app_id;

u64snowflake get_app_id(void) { return g_app_id; }

#define PTY_CHANNEL_ID 1486807756290785400ULL
#define ICON_URL                                                               \
  "https://github.com/MurasakinoNll/c-bot-concord/blob/main/Cf.png?raw=true"

void on_ready(struct discord *client, const struct discord_ready *event) {
  log_info("main bot connected to discord as %s#%s", event->user->username,
           event->user->discriminator);
  g_app_id = event->application->id;
}

void on_message_fallback(struct discord *client,
                         const struct discord_message *event) {
  if (msglimit_enforce(client, event))
    return;
  if (event->channel_id == PTY_CHANNEL_ID) {
    ptyinput_fallback(client, event);
    return;
  }
  cc_trigger_check(client, event);
}

int main(void) {

  setenv("TZ", "UTC", 1);
  tzset();

  struct discord *client = discord_config_init("concord/config.json");
  g_client = client;
  signal(SIGINT, handle_sigint);
  customcom_init();
  ticket_db_init();
  msglimit_db_init();
  rolesync_db_init();
  gpt_init();

  discord_set_on_ready(client, &on_ready);
  discord_set_prefix(client, "+");

  discord_set_on_command(client, "help", &helper_guarded);
  discord_set_on_command(client, "embed", &ticketinit_guarded);
  discord_set_on_command(client, "builder", &json_builder_guarded);
  discord_set_on_command(client, "ticketsweep", &ticketsweep_command_guarded);
  discord_set_on_command(client, "rolecreate", &role_create_guarded);
  discord_set_on_command(client, "roledelete", &role_delete_guarded);
  discord_set_on_command(client, "roleadd", &role_member_add_guarded);
  discord_set_on_command(client, "roleremove", &role_member_remove_guarded);
  discord_set_on_command(client, "v", &verify_guarded);
  discord_set_on_command(client, "verify", &verify_guarded);
  discord_set_on_command(client, "cocverify", &cocverify_guarded);
  discord_set_on_command(client, "close", &close_ticket_guarded);
  discord_set_on_command(client, "cc", &cc_dispatch_guarded);

  discord_set_on_command(client, "ban", &ban_guarded);
  discord_set_on_command(client, "mute", &mute_guarded);
  discord_set_on_command(client, "unban", &unban_guarded);
  discord_set_on_command(client, "unmute", &unmute_guarded);
  discord_set_on_command(client, "purge", &purge_guarded);
  discord_set_on_command(client, "msglimit", &msglimit_command);
  discord_set_on_message_update(client, &msglimit_enforce_edit);

  discord_set_on_command(client, "dungeon", &dungeon_guarded);
  discord_set_on_command(client, "undungeon", &undungeon_guarded);
  discord_set_on_command(client, "harakdoor", &harakdoor_guarded);
  discord_set_on_command(client, "hell", &hell_guarded);
  discord_set_on_command(client, "urban", &urban_command_guarded);
  discord_set_on_command(client, "gpt", &gpt_command_guarded);
  discord_set_on_command(client, "gpt1", &gpt1_command_guarded);
  discord_set_on_command(client, "gptnuke", &gpt_nuke_command_guarded);
  discord_set_on_command(client, "temp", &temp_command_guarded);
  discord_set_on_command(client, "ping", &ping_command_guarded);

  discord_set_on_command(client, "ptystart", &ptystart_command_guarded);
  discord_set_on_command(client, "ptystop", &ptystop_command_guarded);
  discord_set_on_command(client, "exec", &exec_command_guarded);
  discord_set_on_command(client, "rolesync", &rolesync_command_guarded);

  discord_set_on_message_create(client, &on_message_fallback);

  discord_set_on_interaction_create(client, &on_interaction_create);

  discord_set_on_guild_member_add(client, &on_guild_member_add_rolesync);

  discord_set_on_guild_member_remove(client,
                                     &on_guild_member_remove_ticket_close);

  discord_run(client);

  discord_cleanup(client);
}
