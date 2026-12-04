#include "spo_overlay.hpp"

#ifdef AURORA_SPO
#include <array>
#include <cstdlib>
#include <cstring>

#include <SDL3/SDL_gamepad.h>
#include <spo.h>

#include "gl/gl_core.hpp"
#include "internal.hpp"
#endif

namespace aurora::spo_overlay {
#ifdef AURORA_SPO
namespace {
Module Log("aurora::spo_overlay");

bool g_ready = false;
bool g_failed = false;

// SDL_GamepadButton order, SOUTH through TOUCHPAD.
constexpr std::array<spo_button, 21> kButtons{
    SPO_SOUTH, SPO_EAST, SPO_WEST,    SPO_NORTH,   SPO_SELECT,  SPO_GUIDE,   SPO_START,
    SPO_L3,    SPO_R3,   SPO_L1,      SPO_R1,      SPO_UP,      SPO_DOWN,    SPO_LEFT,
    SPO_RIGHT, SPO_MISC, SPO_PADDLE1, SPO_PADDLE2, SPO_PADDLE3, SPO_PADDLE4, SPO_TOUCHPAD};
// SDL_GamepadAxis order.
constexpr std::array<spo_axis, 6> kAxes{SPO_LX, SPO_LY, SPO_RX, SPO_RY, SPO_LT, SPO_RT};

void* get_proc(const char* name, void*) { return gl::get_proc(name); }

// Gives the overlay a controller's held buttons and axes, for pads connected before it started or
// remapped since.
void sync_gamepad(SDL_JoystickID id) {
  SDL_Gamepad* gamepad = SDL_GetGamepadFromID(id);
  if (gamepad == nullptr) {
    spo_input_reset(id);
    return;
  }
  uint32_t held = 0;
  for (size_t i = 0; i < kButtons.size(); ++i) {
    if (SDL_GetGamepadButton(gamepad, static_cast<SDL_GamepadButton>(i))) {
      held |= 1u << kButtons[i];
    }
  }
  std::array<int32_t, SPO_AXIS_COUNT> values{};
  for (size_t i = 0; i < kAxes.size(); ++i) {
    values[kAxes[i]] = SDL_GetGamepadAxis(gamepad, static_cast<SDL_GamepadAxis>(i));
  }
  spo_input_sync(id, held, values.data());
}

bool start() {
  const char* renderer = std::getenv("AURORA_RENDERER");
  const bool starlet = renderer != nullptr && std::strcmp(renderer, "starlet") == 0;
  spo_config config{};
  config.struct_size = sizeof config;
  config.abi_version = SPO_ABI_VERSION;
  config.get_proc_address = get_proc;
  config.config_path = "conf/overlay.ini";
  config.port_name = "Dusklight";
  config.port_version = starlet ? "Starlet renderer" : "Aurora renderer";
  if (const spo_result result = spo_init(&config); result != SPO_OK) {
    Log.error("[overlay] spo_init failed ({})", result);
    return false;
  }
  // Tells the two renderers apart in screenshots.
  spo_indicator_desc indicator{};
  indicator.struct_size = sizeof indicator;
  indicator.key = "starlet";
  indicator.label = "STARLET";
  spo_id id = 0;
  if (spo_register_indicator(&indicator, &id) == SPO_OK) {
    spo_indicator_set(id, starlet ? 1 : 0);
  }
  int count = 0;
  if (SDL_JoystickID* gamepads = SDL_GetGamepads(&count)) {
    for (int i = 0; i < count; ++i) {
      sync_gamepad(gamepads[i]);
    }
    SDL_free(gamepads);
  }
  Log.info("[overlay] sbc-port-overlay {} ({} renderer)", spo_version(), starlet ? "Starlet" : "Aurora");
  return true;
}
} // namespace

void draw(uint32_t width, uint32_t height) {
  if (!g_ready) {
    if (g_failed) {
      return;
    }
    g_ready = start();
    g_failed = !g_ready;
    if (!g_ready) {
      return;
    }
  }
  spo_frame(width, height);
}

bool handle_event(const SDL_Event& event) {
  if (!g_ready) {
    return false;
  }
  switch (event.type) {
  case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
  case SDL_EVENT_GAMEPAD_BUTTON_UP:
    return spo_handle_input(event.gbutton.which,
                            event.gbutton.button < kButtons.size() ? kButtons[event.gbutton.button] : SPO_OTHER,
                            event.gbutton.down ? 1 : 0) != 0;
  case SDL_EVENT_GAMEPAD_AXIS_MOTION:
    if (event.gaxis.axis >= kAxes.size()) {
      return spo_input_captured() != 0;
    }
    return spo_handle_axis(event.gaxis.which, kAxes[event.gaxis.axis], event.gaxis.value) != 0;
  case SDL_EVENT_GAMEPAD_ADDED:
  case SDL_EVENT_GAMEPAD_REMAPPED:
    sync_gamepad(event.gdevice.which);
    return false;
  case SDL_EVENT_GAMEPAD_REMOVED:
    spo_input_reset(event.gdevice.which);
    return false;
  case SDL_EVENT_WINDOW_FOCUS_LOST:
    spo_input_reset(SPO_ALL_CONTROLLERS);
    return false;
  case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
  case SDL_EVENT_GAMEPAD_TOUCHPAD_UP:
  case SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION:
  case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
  case SDL_EVENT_JOYSTICK_AXIS_MOTION:
  case SDL_EVENT_JOYSTICK_BALL_MOTION:
  case SDL_EVENT_JOYSTICK_HAT_MOTION:
  case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
  case SDL_EVENT_JOYSTICK_BUTTON_UP:
    return spo_input_captured() != 0;
  default:
    return false;
  }
}

bool input_captured() { return g_ready && spo_input_captured() != 0; }

void shutdown() {
  if (!g_ready) {
    return;
  }
  if (spo_config_dirty()) {
    spo_config_save();
  }
  spo_shutdown();
  g_ready = false;
}
#else
void draw(uint32_t, uint32_t) {}
bool handle_event(const SDL_Event&) { return false; }
bool input_captured() { return false; }
void shutdown() {}
#endif
} // namespace aurora::spo_overlay
