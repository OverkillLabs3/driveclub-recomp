// bbport: SDL3 window for the Vulkan swapchain (X11 or Wayland).
#include <cstdlib>
#include <cstring>
#include <SDL3/SDL.h>
#ifdef __APPLE__
#include <SDL3/SDL_metal.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#endif
#include "common/assert.h"
#include "common/logging/log.h"
#include "sdl_window.h"
#include "bbport_overlay.h"
#include "bbport_prompts.h"

#ifdef __APPLE__
namespace {
// bbport: the game's 16:9 picture keeps its shape whatever the window or screen. The presenter letterboxes the
// frame inside the swapchain image (FitImage), but Core Animation then scales that image to the view's layer and by
// default stretches it to fill: while a resize, a switch to full screen on a 16:10 MacBook panel or a move between
// displays leaves the swapchain at the old size, the picture was squashed. The layer now scales with the aspect
// kept (kCAGravityResizeAspect) over black, so any such mismatch shows bars instead.
void KeepLayerAspect(void* layer) {
    if (!layer) {
        return;
    }
    auto* gravity = static_cast<id*>(dlsym(RTLD_DEFAULT, "kCAGravityResizeAspect"));
    if (gravity && *gravity) {
        reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(static_cast<id>(layer),
                                                             sel_registerName("setContentsGravity:"), *gravity);
    }
    using GetConstantColor = void* (*)(const void*);
    auto* get_color = reinterpret_cast<GetConstantColor>(dlsym(RTLD_DEFAULT, "CGColorGetConstantColor"));
    auto* black_name = static_cast<const void**>(dlsym(RTLD_DEFAULT, "kCGColorBlack"));
    if (get_color && black_name && *black_name) {
        if (void* black = get_color(*black_name)) {
            reinterpret_cast<void (*)(id, SEL, void*)>(objc_msgSend)(static_cast<id>(layer),
                                                                    sel_registerName("setBackgroundColor:"), black);
        }
    }
}
} // namespace
#endif

namespace Frontend {

/// The buttons a controller has, for its prompts: SDL's type, by vendor and product.
static BbPrompts::Device PadDevice(SDL_JoystickID id) {
    switch (SDL_GetGamepadTypeForID(id)) {
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5:
        return BbPrompts::PlayStation;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
        return BbPrompts::Switch;
    default:
        return BbPrompts::Xbox; // Xbox, and the many controllers that copy its buttons
    }
}

WindowSDL::WindowSDL(s32 width_, s32 height_, const char* title) : width{width_}, height{height_} {
    // Gamepads are sampled by runtime_pad.c; their events are pumped here with the window's.
    // RAWINPUT backend is required for Xbox impulse trigger rumble (SDL_RumbleGamepadTriggers).
    // The hint must be set before SDL initialises the gamepad subsystem.
    { const char *_at = std::getenv("BB_ADAPTIVE_TRIGGERS"), *_it = std::getenv("BB_IMPULSE_TRIGGERS");
      if ((_at && *_at && *_at != '0') || (_it && *_it && *_it != '0')) SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "1"); }
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        UNREACHABLE_MSG("Failed to initialize SDL video: {}", SDL_GetError());
    }
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width_);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height_);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
#ifdef __APPLE__
    // MoltenVK draws to the view's CAMetalLayer (VK_EXT_metal_surface); SDL loads no Vulkan.
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_METAL_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
#else
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
#endif
    const char* fullscreen = std::getenv("BB_FULLSCREEN");
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, fullscreen && fullscreen[0] == '1');
    base_title = title;
    window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    ASSERT_MSG(window, "Failed to create window: {}", SDL_GetError());

    const char* driver = SDL_GetCurrentVideoDriver();
    const SDL_PropertiesID wp = SDL_GetWindowProperties(window);
#ifdef _WIN32
    if (driver && !std::strcmp(driver, "windows")) {
        window_info.type = WindowSystemType::Windows;
        window_info.display_connection = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WIN32_INSTANCE_POINTER, nullptr);
        window_info.render_surface = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    } else
#endif
#ifdef __APPLE__
    if (driver && !std::strcmp(driver, "cocoa")) {
        window_info.type = WindowSystemType::Metal;
        metal_view = SDL_Metal_CreateView(window);
        ASSERT_MSG(metal_view, "Failed to create the Metal view: {}", SDL_GetError());
        window_info.render_surface = SDL_Metal_GetLayer(metal_view);
        KeepLayerAspect(window_info.render_surface);
    } else
#endif
    if (driver && !std::strcmp(driver, "x11")) {
        window_info.type = WindowSystemType::X11;
        window_info.display_connection = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
        window_info.render_surface = reinterpret_cast<void*>(SDL_GetNumberProperty(wp, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
    } else if (driver && !std::strcmp(driver, "wayland")) {
        window_info.type = WindowSystemType::Wayland;
        window_info.display_connection = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
        window_info.render_surface = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);
    } else {
        UNREACHABLE_MSG("Unsupported SDL video driver {}", driver ? driver : "(none)");
    }
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    width = w;
    height = h;
    const bool is_fullscreen = fullscreen && fullscreen[0] == '1';
    if (!is_fullscreen && height_ > 0) {
        const float aspect = static_cast<float>(width_) / static_cast<float>(height_);
        SDL_SetWindowAspectRatio(window, aspect, aspect);
    }
    LOG_INFO(Frontend, "Window {}x{} on {}", w, h, driver);
}

WindowSDL::~WindowSDL() {
#ifdef __APPLE__
    if (metal_view) SDL_Metal_DestroyView(metal_view);
#endif
    SDL_DestroyWindow(window);
}

void WindowSDL::BeginTextInput(const std::string& initial, const std::string& prompt) {
    std::scoped_lock lock{text_mutex};
    text = initial;
    text_prompt = prompt;
    text_state = 0;
    text_requested = true;
}

int WindowSDL::PollTextInput(std::string& out) {
    std::scoped_lock lock{text_mutex};
    out = text;
    return text_state;
}

void WindowSDL::UpdateTextTitle() {
    const std::string title = text_active ? base_title + " \u2014 " + text_prompt + ": " + text + "_  (Enter = OK, Esc = cancel)"
                                          : base_title;
    SDL_SetWindowTitle(window, title.c_str());
    BbOverlay::SetTextEntry(text_active, text_prompt, text);
}

bool WindowSDL::PollEvents() {
    BbOverlay::UpdateMouseCapture(window);
    {
        std::scoped_lock lock{text_mutex};
        if (text_requested) { // SDL text input must be toggled from the window thread
            text_requested = false;
            text_active = true;
            SDL_StartTextInput(window);
            UpdateTextTitle();
        }
    }
    if (!text_active) {
        BbOverlay::UpdateTextInput(window);
    }
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (text_active && (event.type == SDL_EVENT_TEXT_INPUT || event.type == SDL_EVENT_KEY_DOWN)) {
            std::scoped_lock lock{text_mutex};
            if (event.type == SDL_EVENT_TEXT_INPUT) {
                text += event.text.text;
            } else if (event.key.key == SDLK_BACKSPACE && !text.empty()) {
                size_t cut = text.size() - 1; // drop one UTF-8 code point
                while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
                text.erase(cut);
            } else if (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER || event.key.key == SDLK_ESCAPE) {
                text_state = event.key.key == SDLK_ESCAPE ? 2 : 1;
                text_active = false;
                SDL_StopTextInput(window);
            }
            UpdateTextTitle();
            continue;
        }
        // The controller finishes the text dialog too: Cross (A) accepts, Circle (B) cancels.
        if (text_active && event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
            (event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH ||
             event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST)) {
            std::scoped_lock lock{text_mutex};
            text_state = event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH ? 1 : 2;
            text_active = false;
            SDL_StopTextInput(window);
            UpdateTextTitle();
            continue;
        }
        if (BbOverlay::HandleEvent(event)) {
            continue;
        }
        switch (event.type) {
        case SDL_EVENT_KEY_DOWN:
            if (!event.key.repeat) BbPrompts::OnInput(BbPrompts::Keyboard);
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_MOTION:
            BbPrompts::OnInput(BbPrompts::Keyboard);
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            BbPrompts::OnInput(PadDevice(event.gbutton.which));
            break;
        case SDL_EVENT_GAMEPAD_ADDED:
            BbPrompts::OnControllerConnected(PadDevice(event.gdevice.which));
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            if (std::abs(int(event.gaxis.value)) > 16000) BbPrompts::OnInput(PadDevice(event.gaxis.which));
            break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_RESIZED: {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(window, &w, &h);
            width = w;
            height = h;
            break;
        }
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            is_open = false;
            break;
        default:
            break;
        }
    }
    BbPrompts::Apply();
    return is_open;
}

} // namespace Frontend
