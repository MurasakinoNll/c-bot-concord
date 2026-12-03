#ifndef GPT_H
#define GPT_H

#include <concord/discord.h>

/* loads settings.json (api key + model). call once from main() before
 * discord_run. safe to call when the file is missing -- +gpt will just
 * report that it isn't configured. */
void gpt_init(void);

void gpt_command(struct discord *client, const struct discord_message *event);

/* anthropic-backed variant, owner only */
void gpt1_command(struct discord *client, const struct discord_message *event);

/* clears this channel's conversation history */
void gpt_nuke_command(struct discord *client,
                      const struct discord_message *event);

#endif
