#pragma once

#include "aurora/aurora.h"
#include "webgpu/gpu.hpp"

#include <SDL3/SDL_events.h>
#include <aurora/rmlui.hpp>
#include <dawn/webgpu_cpp.h>

namespace aurora::rmlui {

struct RecordedFrame {
  wgpu::BindGroup bindGroup;
  bool overlay = false;
};

void initialize(const AuroraWindowSize& size) noexcept;
void handle_event(SDL_Event& event) noexcept;
RecordedFrame record_frame(const webgpu::Viewport& presentViewport) noexcept;
// AURORA_RENDERER=starlet, main thread before starlet_backend::end_frame: hands the context's
// draws to the Starlet bridge, which draws them over the frame it presents.
void record_starlet_frame() noexcept;
void shutdown() noexcept;

} // namespace aurora::rmlui
