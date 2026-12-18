// SPDX-License-Identifier: GPL-2.0-or-later
// button prompts that follow the input device (prompts.h).

#include "prompts.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <tuple>
#include <vector>

#include <xxhash.h>

#include "prompt_icons.h"
#include "settings.h"
#include "core/memory.h"

extern "C" const unsigned char dc_font_ttf[]; // overlay.cpp

extern "C" size_t runtime_input_keys_for_button(uint32_t button, char* out, size_t size);

namespace DcPrompts {
namespace {

using Bytes = std::vector<uint8_t>;
using DcPromptIcons::HudCount;

/// A button picture found in guest memory: a KG_* icon (its 1 KiB at `base`) or a sprite area
/// of the HUD atlas at `base` (its blocks, gathered row by row). `original` is the game's,
/// `written` the hash of what is there now (ours or the game's): anything else means the game
/// reused the memory.
struct Entry {
    uintptr_t base;
    int icon;       // DcPromptIcons::Icon (a KG_* texture), or -1 for an atlas sprite
    int sprite;     // DcPromptIcons::HudSprite, or -1
    Bytes original;
    uint64_t written;
    int dc = -1;    // a DcPromptIcons::DcIcon (a whole DriveClub icon texture), or -1
    std::array<Bytes, DcPromptIcons::DcStyleCount> looks; // that icon in each DcStyle
};

std::mutex mutex; // entries, the keyboard pictures, searched; never held while guest memory is written
std::vector<Entry> entries;
std::array<Bytes, DcPromptIcons::Count> keyboard_icons;
std::array<Bytes, HudCount> keyboard_sprites;
bool keyboard_ready = false;
// Xbox and Switch (DcPromptIcons::Pad order); empty for an icon that stays the game's own.
std::array<std::array<Bytes, DcPromptIcons::Count>, DcPromptIcons::PadCount> pad_icons;
std::array<std::array<Bytes, HudCount>, DcPromptIcons::PadCount> pad_sprites;
std::set<uintptr_t> searched;      // HUD atlases already looked at
std::atomic<int> device{-1};       // -1 nothing seen yet, else a Device
std::atomic<bool> dirty{false};    // something to write: a new picture, a device or binding change
int shown = PlayStation;           // Apply's last decision (window thread): what guest memory has
int shown_style = -1;              // the DcStyle (or -1, the game's own) Apply last chose

Device Want() {
    switch (DcSettings::Get().button_prompts.load(std::memory_order_relaxed)) {
    case DcSettings::PromptsPlayStation: return PlayStation;
    case DcSettings::PromptsKeyboard: return Keyboard;
    case DcSettings::PromptsXbox: return Xbox;
    case DcSettings::PromptsSwitch: return Switch;
    default: {
        const int used = device.load(std::memory_order_relaxed);
        return used < 0 ? Keyboard : Device(used); // nothing used yet: keyboard
    }
    }
}

/// The Xbox and Switch pictures: they do not depend on the bindings, drawn once.
void DrawPads() {
    for (int pad = 0; pad < DcPromptIcons::PadCount; ++pad) {
        for (int icon = 0; icon < DcPromptIcons::Count; ++icon) {
            DcPromptIcons::Pixels pixels;
            if (!DcPromptIcons::DrawPad(DcPromptIcons::Icon(icon), DcPromptIcons::Pad(pad), pixels)) continue;
            const auto encoded = DcPromptIcons::Encode(pixels);
            pad_icons[pad][icon].assign(encoded.begin(), encoded.end());
        }
        for (int s = 0; s < HudCount; ++s) {
            DcPromptIcons::Pixels pixels;
            if (DcPromptIcons::DrawPad(DcPromptIcons::HudIcon[s], DcPromptIcons::Pad(pad), pixels)) {
                pad_sprites[pad][s] = DcPromptIcons::RenderIconArea(pixels, DcPromptIcons::HudAreas[s]);
            }
        }
    }
}

/// Byte offsets from `base` of an entry's 16-byte pieces: the whole icon, or each block of the
/// sprite's area in the atlas's tiled layout.
std::vector<size_t> Pieces(int sprite, int dc = -1) {
    std::vector<size_t> out;
    if (sprite < 0) {
        const size_t bytes = dc >= 0 ? DcPromptIcons::DcBytes(DcPromptIcons::DcIcon(dc))
                                     : size_t(DcPromptIcons::Bytes);
        for (size_t at = 0; at < bytes; at += 16) out.push_back(at);
        return out;
    }
    const auto& area = DcPromptIcons::HudAreas[sprite];
    for (int by = area.y / 4; by < (area.y + area.h) / 4; ++by) {
        for (int bx = area.x / 4; bx < (area.x + area.w) / 4; ++bx) {
            out.push_back(DcPromptIcons::TiledBlockOffset(bx, by, DcPromptIcons::HudAtlasWidth));
        }
    }
    return out;
}

Bytes Gather(uintptr_t base, int sprite, int dc = -1) {
    Bytes out;
    for (size_t at : Pieces(sprite, dc)) {
        const auto* p = reinterpret_cast<const uint8_t*>(base + at);
        out.insert(out.end(), p, p + 16);
    }
    return out;
}

/// The guest range an entry touches (to check that it is mapped and to invalidate it).
std::pair<uintptr_t, size_t> Range(uintptr_t base, int sprite, int dc = -1) {
    const auto pieces = Pieces(sprite, dc);
    const auto [lo, hi] = std::minmax_element(pieces.begin(), pieces.end());
    return {base + *lo, *hi + 16 - *lo};
}

uint64_t Hash(const Bytes& data) {
    return XXH3_64bits(data.data(), data.size());
}

/// The key cap text for a DriveClub icon from the keyboard bindings ("Enter", "Shift+Z"); empty when nothing is bound.
std::string KeyboardLabel(DcPromptIcons::DcIcon icon) {
    static const uint32_t buttons[DcPromptIcons::DcCount] = {
        0x4000, 0x2000, 0x8000, 0x1000, 0x400, 0x800, 0x100, 0x200, 0x2, 0x4, 0, 0}; // Cross Circle Square Triangle L1 R1 L2 R2 L3 R3
    if (!buttons[icon]) return {};
    char text[64];
    return runtime_input_keys_for_button(buttons[icon], text, sizeof text) ? std::string{text} : std::string{};
}

void Add(uintptr_t base, int icon, int sprite, Bytes original, int dc = -1,
         std::array<Bytes, DcPromptIcons::DcStyleCount> looks = {}) {
    std::scoped_lock lock{mutex};
    for (const Entry& e : entries) {
        if (e.base == base && e.sprite == sprite) return;
    }
    const uint64_t hash = Hash(original);
    entries.push_back({base, icon, sprite, std::move(original), hash, dc, std::move(looks)});
    dirty = true;
}

/// a DriveClub icon texture (one of DcPromptIcons::DcTextures), with its Xbox 360
/// button drawn and encoded now (once per address; the game reuses few).
bool AddDriveclub(uintptr_t address, size_t size, uint32_t width, uint32_t height) {
    for (int i = 0; i < DcPromptIcons::DcCount; ++i) {
        const auto icon = DcPromptIcons::DcIcon(i);
        const auto& t = DcPromptIcons::DcTextures[i];
        if (uint32_t(t.width) != width || uint32_t(t.height) != height || DcPromptIcons::DcBytes(icon) != size) {
            continue;
        }
        Bytes bytes = Gather(address, -1, i);
        if (Hash(bytes) != t.hash) continue;
        {
            std::scoped_lock lock{mutex};
            for (const Entry& e : entries) {
                if (e.base == address && e.dc == i) return true;
            }
        }
        static const bool font = DcPromptIcons::SetFont(dc_font_ttf);
        std::array<Bytes, DcPromptIcons::DcStyleCount> looks;
        for (int style = 0; font && style < DcPromptIcons::DcStyleCount; ++style) {
            const auto pixels = DcPromptIcons::DrawDc(icon, DcPromptIcons::DcStyle(style),
                                                      style == DcPromptIcons::DcKeyboard ? KeyboardLabel(icon) : std::string{});
            if (!pixels.empty()) looks[style] = DcPromptIcons::EncodeDc(icon, pixels, bytes);
        }
        Add(address, -1, -1, std::move(bytes), i, std::move(looks));
        return true;
    }
    return false;
}

} // namespace

void Configure(const char* const* inputs, int count) {
    static const bool font = DcPromptIcons::SetFont(dc_font_ttf);
    if (!font || count != DcPromptIcons::Count) return;
    std::array<DcPromptIcons::Inputs, DcPromptIcons::Count> lists;
    std::array<Bytes, DcPromptIcons::Count> icons;
    for (int i = 0; i < count; ++i) {
        const std::string text = inputs[i] ? inputs[i] : "";
        for (size_t start = 0; start < text.size();) {
            const size_t end = std::min(text.find(' ', start), text.size());
            if (end > start) lists[i].push_back(text.substr(start, end - start));
            start = end + 1;
        }
        const auto icon = DcPromptIcons::Render(lists[i]);
        icons[i].assign(icon.begin(), icon.end());
    }
    std::array<Bytes, HudCount> sprites;
    for (int s = 0; s < HudCount; ++s) {
        sprites[s] = DcPromptIcons::RenderArea(lists[DcPromptIcons::HudIcon[s]], DcPromptIcons::HudAreas[s]);
    }
    std::scoped_lock lock{mutex};
    if (!keyboard_ready) DrawPads();
    keyboard_icons = icons;
    keyboard_sprites = sprites;
    keyboard_ready = true;
    dirty = true;
}

void OnInput(Device value) {
    if (device.exchange(value, std::memory_order_relaxed) != value) dirty = true;
}

void OnControllerConnected(Device value) {
    int unknown = -1;
    if (device.compare_exchange_strong(unknown, value, std::memory_order_relaxed)) dirty = true;
}

void OnUpload(uintptr_t address, size_t size, uint32_t width, uint32_t height, uint32_t levels,
              uint32_t bits) {
    static const bool trace = [] {
        const char* env = std::getenv("DC_PROMPT_TRACE");
        return env && env[0] == '1';
    }();
    if (trace && size <= 256 * 256 * 4) {
        static std::mutex trace_mutex;
        static std::set<uint64_t> seen;
        const uint64_t h = XXH3_64bits(reinterpret_cast<const void*>(address), size);
        std::scoped_lock lock{trace_mutex};
        if (seen.insert(h).second) {
            std::printf("Prompts trace: %ux%u levels %u bits %u, %zu bytes at %#llx, hash %016llx\n", width,
                        height, levels, bits, size, (unsigned long long)address, (unsigned long long)h);
            char name[64];
            std::snprintf(name, sizeof(name), "prompt-trace-%ux%u-%016llx.bin", width, height,
                          (unsigned long long)h);
            if (FILE* f = std::fopen(name, "wb")) {
                std::fwrite(reinterpret_cast<const void*>(address), 1, size, f);
                std::fclose(f);
            }
        }
    }
    if (levels != 1 || bits != 128) return;
    if (AddDriveclub(address, size, width, height)) return;
    if (width == DcPromptIcons::Size && height == DcPromptIcons::Size && size == size_t(DcPromptIcons::Bytes)) {
        // A KG_* icon: the menus' key guides and the buttons in their messages.
        Bytes bytes = Gather(address, -1);
        const uint64_t hash = Hash(bytes);
        for (int i = 0; i < DcPromptIcons::Count; ++i) {
            if (DcPromptIcons::PlayStationHash[i] == hash) Add(address, i, -1, std::move(bytes));
        }
        return;
    }
    if (width == uint32_t(DcPromptIcons::HudAtlasWidth) && height == uint32_t(DcPromptIcons::HudAtlasHeight)) {
        // The HUD atlas: the prompts in the world draw its Circle, Cross and L3.
        {
            std::scoped_lock lock{mutex};
            if (!searched.insert(address).second) return;
        }
        for (int s = 0; s < HudCount; ++s) {
            Bytes bytes = Gather(address, s);
            if (Hash(bytes) == DcPromptIcons::HudPlayStationHash[s]) Add(address, -1, s, std::move(bytes));
        }
    }
}

void Apply() {
    const Device want = Want();
    // Driveclub's icons follow the controller in its chosen look (settings
    // xbox_buttons, playstation_buttons); the game's own for a PS4 look or the keyboard.
    const auto& settings = DcSettings::Get();
    const int style = want == Xbox ? (settings.xbox_buttons ? DcPromptIcons::DcXboxOne : DcPromptIcons::DcXbox360)
                      : want == PlayStation && settings.playstation_buttons ? DcPromptIcons::DcPs5
                      : want == Keyboard ? DcPromptIcons::DcKeyboard
                                         : -1;
    if (!dirty.exchange(false) && want == shown && style == shown_style) return;
    shown = want;
    shown_style = style;

    std::vector<Entry> snapshot;
    std::array<Bytes, DcPromptIcons::Count> icons; // empty: the game's own
    std::array<Bytes, HudCount> sprites;
    {
        std::scoped_lock lock{mutex};
        snapshot = entries;
        // Without the keyboard pictures (input.ini not read yet) the key-guide icons stay the
        // game's for now; DriveClub's icons need none of them.
        if (!keyboard_ready) {
        } else if (want == Keyboard) {
            icons = keyboard_icons;
            sprites = keyboard_sprites;
        } else if (want != PlayStation) {
            const int pad = want == Xbox ? DcPromptIcons::PadXbox : DcPromptIcons::PadSwitch;
            icons = pad_icons[pad];
            sprites = pad_sprites[pad];
        }
    }
    // Written without any lock: a write to a page the texture cache protects faults into it.
    auto* memory = Core::Memory::Instance();
    std::vector<std::tuple<uintptr_t, int, uint64_t>> written; // hash 0: the entry is gone
    static const Bytes none;
    for (const Entry& e : snapshot) {
        const auto [start, length] = Range(e.base, e.sprite, e.dc);
        if (!memory->IsValidMapping(start, length) || Hash(Gather(e.base, e.sprite, e.dc)) != e.written) {
            written.emplace_back(e.base, e.sprite, 0); // unmapped, or the game put something else there
            continue;
        }
        // DriveClub's icons: the chosen look for the controller in use, else the game's own.
        const Bytes& mine = e.dc >= 0 ? (style >= 0 ? e.looks[style] : none)
                            : e.sprite < 0 ? icons[e.icon] : sprites[e.sprite];
        const Bytes& target = mine.empty() ? e.original : mine;
        const uint64_t target_hash = Hash(target);
        if (target_hash == e.written) continue;
        const auto pieces = Pieces(e.sprite, e.dc);
        for (size_t i = 0; i < pieces.size(); ++i) {
            std::memcpy(reinterpret_cast<void*>(e.base + pieces[i]), &target[i * 16], 16);
        }
        memory->InvalidateMemory(start, length);
        written.emplace_back(e.base, e.sprite, target_hash);
    }
    std::scoped_lock lock{mutex};
    for (const auto& [base, sprite, hash] : written) {
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].base != base || entries[i].sprite != sprite) continue;
            if (hash) entries[i].written = hash;
            else entries.erase(entries.begin() + i);
            break;
        }
    }
}

} // namespace DcPrompts

extern "C" void dcgpu_prompts_configure(const char* const* inputs, int count) {
    DcPrompts::Configure(inputs, count);
}
