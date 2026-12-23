// cc -std=c11 -Isrc tests/discord/test_discord.c src/runtime_discord.c -pthread -o t && ./t
#include "runtime_discord.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void put(char *at, const char *text)
{
    const size_t n = strlen(text), room = n > 15 ? n : 15;
    if (n > 15) { char *heap = malloc(n + 1); memcpy(heap, text, n + 1); memcpy(at, &heap, 8); } else strcpy(at, text);
    memcpy(at + 16, &n, 8);
    memcpy(at + 24, &room, 8);
}
static void ptr(char *at, const void *value) { memcpy(at, &value, 8); }
int main(void)
{
    static char image[0x1911200], game[0x1000], world[0x200], holder[0x800], cars[12 * 0x230];
    char raw[400], out[1400];
    RuntimeDiscordText t;
    assert(!runtime_discord_describe(NULL, &t, raw, sizeof(raw)) && !strcmp(t.details, "In the menus") && !t.state[0]);
    assert(!runtime_discord_describe((uint8_t *)image, &t, raw, sizeof(raw)));
    ptr(image + 0x1911100, game); ptr(game + 0x968, world); ptr(world + 0xf8, (void *)0x20000000000); /* freed */
    assert(!runtime_discord_describe((uint8_t *)image, &t, raw, sizeof(raw)));
    ptr(world + 0xf8, holder);
    char *config = holder + 8;
    put(config + 0xf0, "canada_landscape_gui"); *(int *)(config + 0x350) = 1; /* the menus' own scene */
    assert(!runtime_discord_describe((uint8_t *)image, &t, raw, sizeof(raw)) && !strcmp(t.details, "In the menus"));
    put(config + 0xf0, "canada_road_circuit_02_r"); put(config + 0x190, "Race"); put(cars + 8, "fe_458");
    ptr(config + 8, cars); ptr(config + 0x10, cars + sizeof(cars));
    *(int *)(config + 0x350) = 5;
    assert(runtime_discord_describe((uint8_t *)image, &t, raw, sizeof(raw)) == 1);
    assert(!strcmp(t.details, "Race at Fraser Valley, Canada"));
    assert(!strcmp(t.state, "11 opponents, 5 laps"));
    assert(!strcmp(t.car, "Ferrari 458 Italia"));
    assert(runtime_discord_activity(out, sizeof(out), &t, 42, 100, 7));
    assert(strstr(out, "\"name\":\"DRIVECLUB on ") && strstr(out, "\"start\":100000}") && strstr(out, "\"pid\":42"));
    assert(!runtime_discord_activity(out, 50, &t, 42, 100, 7));
    put(config + 0x190, "TimeTrial"); ptr(config + 0x10, cars + 0x230); *(int *)(config + 0x350) = 0;
    assert(runtime_discord_describe((uint8_t *)image, &t, raw, sizeof(raw)) == 1);
    assert(!strcmp(t.details, "Time trial at Fraser Valley") && !strcmp(t.state, "Ferrari 458 Italia"));
    puts("ok");
    return 0;
}
