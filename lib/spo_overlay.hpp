#pragma once

#include <SDL3/SDL_events.h>

#include <cstdint>

// sbc-port-overlay: the performance HUD and its settings menu over the presented frame. Built with
// AURORA_SPO_DIR; without it every call does nothing. Every call runs on the thread that polls
// events and presents frames.
namespace aurora::spo_overlay {
// Draws into the bound default framebuffer after the frame is scaled to the window.
void draw(uint32_t width, uint32_t height);
// Feeds a gamepad event to the overlay menu. True when the menu took it from the game.
bool handle_event(const SDL_Event& event);
// True while the menu is open or holds buttons pressed in it.
bool input_captured();
void shutdown();
} // namespace aurora::spo_overlay
