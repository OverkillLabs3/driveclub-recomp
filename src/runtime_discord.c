// SPDX-License-Identifier: GPL-2.0-or-later
// Discord status while the game runs: the event, the track, the opponents. It talks to the Discord
// app on this computer over its local IPC, so there is no login and nothing goes over the network
// from here. Discord drops the status when the connection closes, which includes the game ending.
// DC_DISCORD=0 turns it off.
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "runtime_discord.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#define PLATFORM "Windows"
#else
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
#ifdef __APPLE__
#define PLATFORM "Mac"
#else
#define PLATFORM "Linux"
#endif
#endif

#define APP_ID "1585104382167351359"
#define ICON "https://raw.githubusercontent.com/OverkillLabs3/driveclub-recomp/main/docs/launcher/app-icon-v7.png"

// ---- What the player is doing, from the game's race settings (eboot 1.28) ----

// Reads that may hit memory the game has freed: they fail instead of faulting.
static int peek(uintptr_t address, void *out, size_t size)
{
    if (address < 0x10000) return 0;
#ifdef _WIN32
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (const void *)address, out, size, &got) && got == size;
#else
    const struct iovec local = {out, size}, remote = {(void *)address, size};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
#endif
}

static uintptr_t pointer(uintptr_t address)
{
    uintptr_t value = 0;
    return peek(address, &value, sizeof(value)) ? value : 0;
}

static int32_t number(uintptr_t address)
{
    int32_t value = 0;
    return peek(address, &value, sizeof(value)) ? value : 0;
}

// The game's std::string whose text is at `address`: short text in place, longer text behind a
// pointer; its length is at +16 and its room at +24.
static void text_at(uintptr_t address, char *out, size_t size)
{
    out[0] = 0;
    const uintptr_t length = pointer(address + 16), room = pointer(address + 24);
    if (!length || length >= size || room < length) return;
    if (!peek(room > 15 ? pointer(address) : address, out, length)) return;
    out[length] = 0;
    for (size_t i = 0; i < length; ++i)
        if ((unsigned char)out[i] < 32 || (unsigned char)out[i] > 126) {
            out[0] = 0;
            return;
        }
}

static int has(const char *text, const char *part)
{
    const size_t n = strlen(part);
    for (; *text; ++text) {
        size_t i = 0;
        while (i < n && tolower((unsigned char)text[i]) == part[i]) ++i;
        if (i == n) return 1;
    }
    return 0;
}

// The base game's names, by how the ID starts: _n and _r are one track's two directions.
static const char *track_name(const char *id)
{
    static const char *const known[][2] = {
        {"canada_road_circuit_01", "Oliver's Landing, Canada"}, {"canada_road_circuit_02", "Fraser Valley, Canada"},
        {"canada_dlc_road_circuit_03", "Sinclair Point, Canada"}, {"canada_race_track", "Maplewood, Canada"},
        {"chile_road_circuit_01", "Chungara Lake, Chile"}, {"chile_road_circuit_02", "Salar de Surire, Chile"},
        {"chile_race_track", "Autodromo Frontera, Chile"}, {"india_road_circuit_01", "Glenmorgan, India"},
        {"india_road_circuit_02", "Bandipur, India"}, {"india_dlc_road_circuit_03", "Yedappalli, India"},
        {"india_race_track", "Tamil Nadu, India"}, {"norway_road_circuit_01", "Sentraltind, Norway"},
        {"norway_road_circuit_02", "Skjolden, Norway"}, {"norway_dlc_road_circuit_03", "Atlanterhavsvegen, Norway"},
        {"norway_race_track", "Sognefjord, Norway"}, {"uk_road_circuit_01", "Loch Duich, Scotland"},
        {"uk_road_circuit_02", "Kinloch, Scotland"}, {"uk_race_track", "Black Hills, Scotland"},
        {"japan_road_circuit_01", "Takahagi Hills, Japan"}, {"japan_road_circuit_02", "Lake Shoji, Japan"},
        {"japan_dlc_road_circuit_03", "Kobago, Japan"}, {"japan_race_track", "Asigiri Highland, Japan"},
        // Routes whose own name is not known: the country.
        {"canada_", "Canada"}, {"chile_", "Chile"}, {"india_", "India"}, {"norway_", "Norway"}, {"uk_", "Scotland"},
        {"japan_", "Japan"}};
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); ++i)
        if (!strncmp(id, known[i][0], strlen(known[i][0]))) return known[i][1];
    return NULL;
}

static const char *car_name(const char *id)
{
    static const char *const known[][2] = {
        {"mc_p1", "McLaren P1"}, {"pa_hu", "Pagani Huayra"}, {"ko_ag", "Koenigsegg Agera R"},
        {"he_ve_gt", "Hennessey Venom GT"}, {"pa_zo", "Pagani Zonda R"}, {"fe_458", "Ferrari 458 Italia"},
        {"fe_f12", "Ferrari F12berlinetta"}, {"au_r8", "Audi R8 V10 plus"}, {"mc_mp_12", "McLaren 12C"},
        {"as_ma_177", "Aston Martin One-77"}, {"me_sl_am", "Mercedes-Benz SLS AMG Black Series"}, {"bm_m4", "BMW M4"},
        {"me_gt_am", "Mercedes-AMG GT S"}, {"au_rs6", "Audi RS 6 Avant"}, {"ma_mc_st", "Maserati GranTurismo MC Stradale"},
        {"lo_ex", "Lotus Exige S"}, {"au_rs5", "Audi RS 5"}, {"bm_m2", "BMW M235i"}, {"ren_dez", "Renault DeZir"},
        {"vw_golf_gti", "Volkswagen Golf GTI"}, {"mi_jcw", "MINI John Cooper Works GP"}, {"ren_cl", "Renault Clio RS"}};
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); ++i)
        if (!strcmp(id, known[i][0])) return known[i][1];
    return NULL;
}

// What a profile shows of a line before it cuts it off.
enum { LINE = 34 };

// Another part of the line, if there is room for it.
static void add(char *out, size_t size, const char *text)
{
    const size_t n = strlen(out);
    if (n + (n ? 2 : 0) + strlen(text) > LINE) return;
    snprintf(out + n, size - n, "%s%s", n ? ", " : "", text);
}

int runtime_discord_describe(const uint8_t *image, RuntimeDiscordText *out, char *raw, size_t raw_size)
{
    memset(out, 0, sizeof(*out));
    if (raw_size) raw[0] = 0;
    snprintf(out->details, sizeof(out->details), "In the menus");
    if (!image) return 0;
    const uintptr_t game = pointer((uintptr_t)image + 0x1911100);
    const uintptr_t world = game ? pointer(game + 0x968) : 0;
    const uintptr_t holder = world ? pointer(world + 0xf8) : 0;
    if (!holder) return 0;
    const uintptr_t config = holder + 8;
    char track[64], mission[64], script[64], car[64] = "", part[96];
    text_at(config + 0xf0, track, sizeof(track));
    if (!track[0] || !strcmp(track, "unk")) return 0;
    text_at(config + 0x190, mission, sizeof(mission));
    text_at(config + 0x1b8, script, sizeof(script));
    const uintptr_t cars = pointer(config + 8), cars_end = pointer(config + 0x10);
    const size_t count = cars && cars_end > cars && (cars_end - cars) % 0x230 == 0 ? (cars_end - cars) / 0x230 : 0;
    if (!count || has(track, "landscape")) return 0; // the scene behind the menus: a track with nobody on it
    if (count <= 64) text_at(cars + 8, car, sizeof(car));
    const int laps = number(config + 0x350), sprint = number(config + 0x3a8);
    const int round = number(config + 0x80), rounds = number(config + 0x84);
    const int team = number(config + 0x35c) & 0xff;
    if (raw_size)
        snprintf(raw, raw_size, "track '%s' mission '%s' script '%s' cars %zu first '%s' laps %d sprint %d team %d round %d/%d",
                 track, mission, script, count, car, laps, sprint, team, round, rounds);

    const char *kind = "Race";
    if (has(mission, "drift") || has(script, "drift")) kind = "Drift";
    else if (has(mission, "timetrial") || has(mission, "time trial") || has(script, "timetrial")) kind = "Time trial";
    else if (has(mission, "topspeed") || has(mission, "top_speed") || has(script, "topspeed")) kind = "Top speed";
    else if (has(mission, "sprint") || has(script, "sprint")) kind = "Sprint";
    const char *name = track_name(track);
    snprintf(out->details, sizeof(out->details), "%s%s%s%s", team == 1 ? "Team: " : "", kind, name ? " at " : "", name ? name : "");
    char *country = strrchr(out->details, ',');
    if (strlen(out->details) > LINE && country) *country = 0;
    if (count > 1 && count <= 64) {
        snprintf(part, sizeof(part), "%zu opponent%s", count - 1, count == 2 ? "" : "s");
        add(out->state, sizeof(out->state), part);
    }
    if (laps > 0 && laps < 100) {
        snprintf(part, sizeof(part), "%d lap%s", laps, laps == 1 ? "" : "s");
        add(out->state, sizeof(out->state), part);
    }
    if (rounds > 1 && rounds < 100 && round >= 0 && round <= rounds) {
        snprintf(part, sizeof(part), "round %d of %d", round, rounds);
        add(out->state, sizeof(out->state), part);
    }
    if ((name = car_name(car))) {
        snprintf(out->car, sizeof(out->car), "%s", name);
        add(out->state, sizeof(out->state), name);
    }
    return 1;
}

// The SET_ACTIVITY command. The texts come from the tables and numbers above: nothing to escape.
size_t runtime_discord_activity(char *out, size_t size, const RuntimeDiscordText *text, long pid, long long start,
                                unsigned nonce)
{
    char state[160] = "";
    if (text->state[0]) snprintf(state, sizeof(state), "\"state\":\"%s\",", text->state);
    const int n = snprintf(out, size,
                           "{\"cmd\":\"SET_ACTIVITY\",\"nonce\":\"%u\",\"args\":{\"pid\":%ld,\"activity\":{\"type\":0,"
                           "\"name\":\"DRIVECLUB on " PLATFORM "\",\"details\":\"%s\",%s\"timestamps\":{\"start\":%lld},"
                           "\"assets\":{\"large_image\":\"" ICON "\",\"large_text\":\"%s%s" PLATFORM "\"}}}}",
                           nonce, pid, text->details, state, start * 1000, text->car, text->car[0] ? ", " : "");
    return n > 0 && (size_t)n < size ? (size_t)n : 0;
}

// ---- Discord's local IPC: a named pipe or a Unix socket, frames of {opcode, length, JSON} ----

#ifdef _WIN32
typedef HANDLE Channel;
#define CLOSED INVALID_HANDLE_VALUE

static Channel channel_open(void)
{
    char name[32];
    for (int i = 0; i < 10; ++i) {
        snprintf(name, sizeof(name), "\\\\.\\pipe\\discord-ipc-%d", i);
        const HANDLE pipe = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (pipe != INVALID_HANDLE_VALUE) return pipe;
    }
    return CLOSED;
}

static int channel_move(Channel c, void *data, size_t size, int write)
{
    for (size_t done = 0; done < size;) {
        DWORD n = 0;
        const BOOL ok = write ? WriteFile(c, (char *)data + done, (DWORD)(size - done), &n, NULL)
                              : ReadFile(c, (char *)data + done, (DWORD)(size - done), &n, NULL);
        if (!ok || !n) return 0;
        done += n;
    }
    return 1;
}

static void channel_close(Channel c) { CloseHandle(c); }
#else
typedef int Channel;
#define CLOSED (-1)

static Channel channel_open(void)
{
    // Where Discord puts its socket: the plain app, then the Flatpak and Snap builds.
    static const char *const inside[] = {"", "app/com.discordapp.Discord/", ".flatpak/com.discordapp.Discord/xdg-run/",
                                         "snap.discord/"};
    const char *const folders[] = {getenv("XDG_RUNTIME_DIR"), getenv("TMPDIR"), getenv("TMP"), getenv("TEMP"), "/tmp"};
    for (size_t f = 0; f < sizeof(folders) / sizeof(folders[0]); ++f) {
        if (!folders[f] || !folders[f][0]) continue;
        for (size_t s = 0; s < sizeof(inside) / sizeof(inside[0]); ++s)
            for (int i = 0; i < 10; ++i) {
                struct sockaddr_un address = {.sun_family = AF_UNIX};
                const int n = snprintf(address.sun_path, sizeof(address.sun_path), "%s/%sdiscord-ipc-%d", folders[f],
                                       inside[s], i);
                if (n < 0 || (size_t)n >= sizeof(address.sun_path) || access(address.sun_path, F_OK)) continue;
                const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
                if (fd < 0) return CLOSED;
#ifdef SO_NOSIGPIPE
                const int on = 1;
                setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
                if (!connect(fd, (const struct sockaddr *)&address, sizeof(address))) return fd;
                close(fd);
            }
    }
    return CLOSED;
}

static int channel_move(Channel c, void *data, size_t size, int write)
{
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL; // Discord quitting must not end the game
#else
    const int flags = 0;
#endif
    for (size_t done = 0; done < size;) {
        const ssize_t n = write ? send(c, (char *)data + done, size - done, flags) : recv(c, (char *)data + done, size - done, 0);
        if (n <= 0) return 0;
        done += (size_t)n;
    }
    return 1;
}

static void channel_close(Channel c) { close(c); }
#endif

// Sends one frame and reads Discord's answer into `reply`. 0 when the connection is gone.
static int exchange(Channel c, uint32_t opcode, const char *json, char *reply, size_t size)
{
    char frame[1600];
    const uint32_t length = (uint32_t)strlen(json);
    if (length + 8 > sizeof(frame)) return 0;
    memcpy(frame, &opcode, 4);
    memcpy(frame + 4, &length, 4);
    memcpy(frame + 8, json, length);
    if (!channel_move(c, frame, length + 8, 1)) return 0;
    uint32_t header[2];
    if (!channel_move(c, header, sizeof(header), 0)) return 0;
    size_t left = header[1], kept = 0;
    while (left) {
        char chunk[256];
        const size_t n = left < sizeof(chunk) ? left : sizeof(chunk);
        if (!channel_move(c, chunk, n, 0)) return 0;
        const size_t fits = kept + n < size ? n : size - 1 - kept;
        memcpy(reply + kept, chunk, fits);
        kept += fits;
        left -= n;
    }
    reply[kept] = 0;
    return header[0] == 1; // a frame; 2 is Discord closing the connection
}

// ---- The status thread ----

static void rest(int seconds)
{
#ifdef _WIN32
    Sleep((DWORD)seconds * 1000);
#else
    sleep((unsigned)seconds);
#endif
}

static void *status_thread(void *image)
{
    static char reply[2048];
    RuntimeDiscordText shown, now;
    char raw[400], raw_said[400] = "", body[1400];
    Channel c = CLOSED;
    time_t start = time(NULL);
    unsigned nonce = 0;
    int said_refused = 0;
#ifdef _WIN32
    const long pid = (long)GetCurrentProcessId();
#else
    const long pid = (long)getpid();
#endif
    memset(&shown, 0, sizeof(shown));
    RuntimeDiscordText last = {0};
    for (;;) {
        rest(5); // Discord takes at most five updates in 20 seconds
        runtime_discord_describe(image, &now, raw, sizeof(raw));
        if (strcmp(raw, raw_said)) {
            printf("Discord: event: %s\n", raw[0] ? raw : "none");
            strcpy(raw_said, raw);
        }
        if (memcmp(&now, &last, sizeof(now))) start = time(NULL), last = now; // the timer restarts with the text
        if (c == CLOSED) {
            c = channel_open();
            if (c == CLOSED) {
                rest(25); // Discord is not running: look again later
                continue;
            }
            if (!exchange(c, 0, "{\"v\":1,\"client_id\":\"" APP_ID "\"}", reply, sizeof(reply))) {
                channel_close(c);
                c = CLOSED;
                rest(25);
                continue;
            }
            printf("Discord: connected\n");
            memset(&shown, 0, sizeof(shown));
        }
        if (!memcmp(&now, &shown, sizeof(now))) continue;
        if (!runtime_discord_activity(body, sizeof(body), &now, pid, (long long)start, ++nonce)) continue;
        if (!exchange(c, 1, body, reply, sizeof(reply))) {
            channel_close(c);
            c = CLOSED;
            continue;
        }
        if (strstr(reply, "\"evt\":\"ERROR\"")) {
            if (!said_refused++) printf("Discord: the status was refused: %.300s\n", reply);
        } else
            printf("Discord: status \"%s\" \"%s\"%s\n", now.details, now.state,
                   strstr(reply, "DRIVECLUB on " PLATFORM) ? "" : " (title not taken)");
        shown = now;
    }
    return NULL;
}

void runtime_discord_start(const uint8_t *image)
{
    const char *off = getenv("DC_DISCORD");
    if (off && !strcmp(off, "0")) return;
    pthread_t thread;
    if (!pthread_create(&thread, NULL, status_thread, (void *)image)) pthread_detach(thread);
}
