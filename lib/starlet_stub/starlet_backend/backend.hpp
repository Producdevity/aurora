#pragma once

#include <cstddef>
#include <cstdint>

union SDL_Event;
namespace Rml {
class Context;
class RenderInterface;
} // namespace Rml

// Stand-in for the Starlet bridge when AURORA_STARLET_DIR is not set: every hook is inert.
namespace aurora::starlet_backend {
constexpr bool enabled() noexcept { return false; }
inline void process(const std::uint8_t*, std::size_t) {}
inline void end_frame() {}
inline void set_gl_attributes() {}
inline bool initialize() { return false; }
inline void shutdown() {}
inline bool peek_depth(std::uint16_t, std::uint16_t, std::uint32_t&) { return false; }
inline void set_frame_buffer_scale(float) {}
inline const void* texture_data(const void* data, std::size_t) { return data; }
inline void use_array(unsigned, const void*, std::size_t) {}
inline void use_texture(unsigned, const void*, std::uint32_t, std::uint32_t, std::uint32_t, bool) {}
inline void use_palette(const void*, std::size_t) {}
inline void use_copy_destination(const void*) {}
inline void drop_copy_destination(const void*) {}
inline void note_pointer_write() {}
inline void note_display_list(const void*, std::size_t) {}
inline bool overlay_event(union SDL_Event&) { return false; }
inline Rml::RenderInterface* rmlui_interface() { return nullptr; }
inline void rmlui_record(Rml::Context&, int, int, int, int) {}
} // namespace aurora::starlet_backend
