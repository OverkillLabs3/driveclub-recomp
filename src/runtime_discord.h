// SPDX-License-Identifier: GPL-2.0-or-later
// Discord status while the game runs (runtime_discord.c).
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct {
    char details[128]; // "Race at Fraser Valley, Canada"
    char state[128];   // "11 opponents, 5 laps"
    char car[64];      // shown over the picture; in `state` too when it fits
} RuntimeDiscordText;

// Starts the status thread unless DC_DISCORD=0; `image` is the loaded game.
void runtime_discord_start(const uint8_t *image);

// Tested on the PC (tests/discord). 1 in an event, 0 in the menus; `raw`: the game's own values.
int runtime_discord_describe(const uint8_t *image, RuntimeDiscordText *out, char *raw, size_t raw_size);
size_t runtime_discord_activity(char *out, size_t size, const RuntimeDiscordText *text, long pid, long long start,
                                unsigned nonce);
