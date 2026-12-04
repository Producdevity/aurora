#include "backend.hpp"

#include "aurora_stream.hpp"
#include "host_memory.hpp"
#include "issues.hpp"

#include "../dolphin/os/internal.hpp"
#include "../gfx/render_worker.hpp"
#include "../gl/gl_core.hpp"
#include "../gl/state.hpp"
#include "../gx/gx.hpp"
#include "../gx/fifo.hpp"
#include "../webgpu/gpu.hpp"

#include <dolphin/gx/GXCommandList.h>

#include "starlet/gx/efb_clear.hpp"
#include "starlet/gx/gles/renderer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unordered_set>
#include <vector>

extern "C" unsigned aurora_bench_ticks();
extern "C" bool aurora_bench_demo_position(unsigned* index, unsigned* frame);

namespace aurora::starlet_backend {
namespace {
Module Log("aurora::starlet");
// Aurora's non-stencil UI passes can leave an invalid cached stencil enum pending.
// Check at ownership boundaries so Starlet still diagnoses only its own GL calls.
void clear_aurora_errors() {
  static std::unordered_set<gl::GLenum> reported;
  for (unsigned i = 0; i < 16; ++i) {
    const auto error = gl::gl.GetError();
    if (error == gl::GL_NO_ERROR) break;
    if (reported.insert(error).second) {
      Log.warn("Shared context had Aurora GL error 0x{:x} before Starlet took control", error);
    }
  }
}

// Microseconds the render worker spent in Starlet's GL tasks.
std::atomic<std::uint64_t> gl_task_us{0};

// Counts failures by message, so a frame of rejected draws logs once per kind.
class Failures {
public:
  void note(const char* what, const starlet::gx::State* state = nullptr) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++counts_[what];
      ++total_;
    }
    issues::report(what, state);
  }
  std::string summary() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string text;
    for (const auto& [what, count] : counts_) {
      text += fmt::format(" [{}x {}]", count, what.substr(0, 80));
    }
    return text;
  }
  std::uint64_t total() const { return total_; }

private:
  std::mutex mutex_;
  std::map<std::string, std::uint64_t> counts_;
  std::atomic<std::uint64_t> total_{0};
};

class DrawSink final : public starlet::gx::CommandSink {
public:
  DrawSink(starlet::gx::GlesRenderer& renderer, Failures& failures) : renderer_(renderer), failures_(failures) {}
  // Rejected draws are skipped and counted; the decoder keeps going.
  // One traced frame: every draw's shape, outcome and time, for offline analysis.
  struct TraceRow {
    std::uint16_t count;
    std::uint8_t primitive, position, format, components, explicit_matrices, outcome, textures;
    std::uint32_t stride, row, ns, bytes;
    std::uint64_t bp, xf_registers, xf_memory, gap_ns;
    std::uint32_t array, fingerprint, runs, total;
    std::uint8_t host_order, generation_zero;
    std::uint32_t blend, genmode, image0, tev_color, tev_alpha, index, address0, address1;
    std::uint32_t channels[4], lights_used, scissor0, scissor1, scissor_offset, resident_hits, materialized, uploads;
    float viewport[6];
    std::uintptr_t source;
  };
  std::chrono::steady_clock::time_point last_end;
  bool tracing = false;
  std::vector<TraceRow> trace;

  // AB_SKIP_DRAWS=first-end drops those draws of every frame, counted from zero.
  std::uint32_t frame_draw = 0;
  std::uint32_t skip_first = 0, skip_end = 0, dump_texture = 0, dumped = 0;
  std::vector<std::uint32_t> skip_textures;

  bool draw(const starlet::gx::State& state, const starlet::gx::Draw& draw, starlet::gx::MemoryReader& memory) override {
    if (frame_draw++ >= skip_first && frame_draw <= skip_end) {
      return true;
    }
    if (!skip_textures.empty() &&
        std::find(skip_textures.begin(), skip_textures.end(), state.bp(0x94) << 5) != skip_textures.end()) {
      return true;
    }
    // AB_DUMP_TEXTURE=address dumps the first draws sampling it in the traced frame.
    if (dump_texture && tracing && (state.bp(0x94) << 5) == dump_texture && dumped < 2) {
      ++dumped;
      std::fprintf(stderr, "[starlet-dump] draw prim %02x count %u runs %u\n[starlet-dump] bp", draw.primitive, draw.vertex_count,
                   draw.run_count);
      for (unsigned a = 0; a < 256; ++a) std::fprintf(stderr, "%s%02x=%06x", a % 8 ? " " : "\n[starlet-dump] ", a, state.bp(a));
      std::fprintf(stderr, "\n[starlet-dump] xf");
      for (unsigned a = 0x1000; a < 0x1058; ++a) std::fprintf(stderr, "%s%04x=%08x", a % 8 ? " " : "\n[starlet-dump] ", a, state.xf(a));
      std::fprintf(stderr, "\n[starlet-dump] texmtx rows");
      for (unsigned row = 0; row < 64; ++row) {
        std::fprintf(stderr, "%s%02u:", row % 4 ? " " : "\n[starlet-dump] ", row);
        for (unsigned c = 0; c < 4; ++c) {
          const auto word = state.xf(row * 4 + c);
          float v;
          std::memcpy(&v, &word, 4);
          std::fprintf(stderr, " %g", v);
        }
      }
      std::fprintf(stderr, "\n[starlet-dump] post 61:");
      for (unsigned a = 0x5f4; a < 0x600; ++a) {
        const auto word = state.xf(a);
        float v;
        std::memcpy(&v, &word, 4);
        std::fprintf(stderr, " %g", v);
      }
      std::fprintf(stderr, "\n[starlet-dump] cp matrix %08x %08x vcd %08x %08x vat %08x %08x %08x color arrays %08x %08x strides %u %u\n",
                   state.cp(0x30), state.cp(0x40), state.cp(0x50), state.cp(0x60), state.cp(0x70 + (draw.primitive & 7)),
                   state.cp(0x80 + (draw.primitive & 7)), state.cp(0x90 + (draw.primitive & 7)), state.cp(0xa2), state.cp(0xa3),
                   state.cp(0xb2), state.cp(0xb3));
      {
        const auto base = state.cp(0xa0), stride = state.cp(0xb0) & 0xff;
        const auto positions = memory.view(base, 64);
        std::fprintf(stderr, "[starlet-dump] position array %08x stride %u bytes", base, stride);
        for (std::size_t i = 0; i < positions.size && i < 64; ++i) std::fprintf(stderr, " %02x", positions.data[i]);
        const auto texcoords = memory.view(state.cp(0xa4), 32);
        std::fprintf(stderr, "\n[starlet-dump] tex0 array %08x stride %u bytes", state.cp(0xa4), state.cp(0xb4) & 0xff);
        for (std::size_t i = 0; i < texcoords.size && i < 32; ++i) std::fprintf(stderr, " %02x", texcoords.data[i]);
        std::fprintf(stderr, "\n");
      }
      for (unsigned light = 0; light < 8; ++light) {
        const unsigned base = 0x600 + light * 16;
        std::fprintf(stderr, "[starlet-dump] light %u color %08x", light, state.xf(base + 3));
        for (unsigned k = 4; k < 16; ++k) {
          const auto word = state.xf(base + k);
          float v;
          std::memcpy(&v, &word, 4);
          std::fprintf(stderr, " %g", v);
        }
        std::fprintf(stderr, "\n");
      }
      std::fprintf(stderr, "[starlet-dump] tev registers");
      for (unsigned half = 0; half < 8; ++half) std::fprintf(stderr, " %06x", state.tev_register(false, half));
      std::fprintf(stderr, " konst");
      for (unsigned half = 0; half < 8; ++half) std::fprintf(stderr, " %06x", state.tev_register(true, half));
      std::fprintf(stderr, "\n");
      // AB_DUMP_MAP=n dumps texture map n of the matched draw, with its mipmaps.
      static const unsigned dump_map = [] {
        const char* value = std::getenv("AB_DUMP_MAP");
        return value && *value ? unsigned(std::atoi(value)) & 3 : 0u;
      }();
      const auto image0 = state.bp(0x88 + dump_map);
      const auto dump_address = dump_map ? state.bp(0x94 + dump_map) << 5 : dump_texture;
      const unsigned levels = ((state.bp(0x84 + dump_map) >> 8 & 0xff) + 15) / 16 + 1;
      const unsigned width = (image0 & 1023) + 1, height = ((image0 >> 10) & 1023) + 1, format = (image0 >> 20) & 15;
      const unsigned tile_w = format <= 1 || format == 8 || format == 14 ? 8 : format == 9 || format == 2 || format == 10 ? 8 : 4;
      const unsigned tile_h = format == 0 || format == 8 || format == 14 ? 8 : 4;
      std::size_t bytes = 0;
      for (unsigned level = 0, w = width, h = height; level < levels; ++level, w = std::max(1u, w / 2), h = std::max(1u, h / 2))
        bytes += std::size_t((w + tile_w - 1) / tile_w) * ((h + tile_h - 1) / tile_h) * (format == 6 ? 64 : 32);
      const auto view = memory.view(dump_address, bytes);
      if (FILE* out = dumped == 1 ? std::fopen("ab-texture.bin", "wb") : nullptr) {
        if (view.data) std::fwrite(view.data, 1, view.size, out);
        std::fclose(out);
      }
      std::fprintf(stderr, "[starlet-dump] texture map %u %ux%u format %u levels %u bytes %zu read %zu vertices", dump_map, width, height, format, levels, bytes, view.size);
      for (std::size_t i = 0; i < draw.vertices.size && i < 96; ++i) std::fprintf(stderr, "%s%02x", i % 32 ? "" : "\n[starlet-dump] ", draw.vertices.data[i]);
      std::fprintf(stderr, "\n");
    }
    starlet::gx::GlesDirectStats before;
    std::chrono::steady_clock::time_point start;
    if (tracing) {
      before = renderer_.stats().direct;
      start = std::chrono::steady_clock::now();
    }
    try {
      renderer_.draw_direct(state, draw, memory, starlet::gx::TextureCmprModel::gx_candidate_v1);
      ++draws;
      if (tracing) {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
        const auto after = renderer_.stats().direct;
        TraceRow row{};
        row.count = draw.vertex_count;
        row.primitive = draw.primitive;
        row.position = static_cast<std::uint8_t>(draw.layout.position.mode);
        row.format = draw.layout.position.format;
        row.components = draw.layout.position.components;
        for (bool m : draw.layout.matrix_indices) row.explicit_matrices += m;
        for (const auto& t : draw.layout.texcoords) row.textures += t.mode != starlet::gx::AttributeMode::none;
        row.stride = static_cast<std::uint32_t>(draw.layout.stride);
        row.row = state.matrix_index(0);
        row.ns = static_cast<std::uint32_t>(ns);
        row.resident_hits = static_cast<std::uint32_t>(after.resident_hits - before.resident_hits);
        row.materialized = static_cast<std::uint32_t>(after.materialized - before.materialized);
        row.uploads = static_cast<std::uint32_t>(after.texture_uploads - before.texture_uploads);
        row.bytes = static_cast<std::uint32_t>(after.geometry_validated_bytes - before.geometry_validated_bytes +
                                               after.texture_hash_bytes - before.texture_hash_bytes);
        row.blend = state.bp(0x41);
        row.genmode = state.bp(0x00);
        row.image0 = state.bp(0x88);
        {
          const unsigned stages = ((state.bp(0) >> 10) & 15) + 1;
          row.tev_color = state.bp(0xc0 + 2 * (stages - 1));
          row.tev_alpha = state.bp(0xc1 + 2 * (stages - 1));
        }
        row.index = frame_draw - 1;
        row.address0 = state.bp(0x94) << 5;
        row.address1 = state.bp(0x95) << 5;
        for (unsigned i = 0; i < 4; ++i) row.channels[i] = state.xf(0x100e + i);
        row.lights_used = state.xf(0x1009);
        row.scissor0 = state.bp(0x20); row.scissor1 = state.bp(0x21); row.scissor_offset = state.bp(0x59);
        for (unsigned i = 0; i < 6; ++i) { const auto w = state.xf(0x101a + i); std::memcpy(&row.viewport[i], &w, 4); }
        row.array = state.cp(0xa0);
        row.runs = draw.run_count;
        row.total = draw.total_vertices();
        {
          const auto view = memory.array_view(row.array);
          row.host_order = view.host_order;
          row.generation_zero = view.bytes.data && !view.generation;
        }
        row.source = reinterpret_cast<std::uintptr_t>(draw.vertices.data);
        row.fingerprint = 2166136261u;
        for (std::size_t i = 0; i < draw.vertices.size; ++i) row.fingerprint = (row.fingerprint ^ draw.vertices.data[i]) * 16777619u;
        row.bp = state.bp_revision();
        row.xf_registers = state.xf_register_revision();
        row.xf_memory = state.xf_memory_revision();
        row.gap_ns = trace.empty() ? 0 : std::chrono::duration_cast<std::chrono::nanoseconds>(start - last_end).count();
        last_end = std::chrono::steady_clock::now();
        row.outcome = after.culled_draws != before.culled_draws       ? 'C'
                      : after.zero_area != before.zero_area           ? 'Z'
                      : after.unready_draws != before.unready_draws   ? 'U'
                      : after.batched_draws != before.batched_draws   ? 'B'
                      : after.geometry_hits != before.geometry_hits   ? 'H'
                      : after.geometry_misses != before.geometry_misses ? 'M'
                                                                       : 'S';
        trace.push_back(row);
      }
    } catch (const std::exception& e) {
      failures_.note(e.what(), &state);
      static unsigned traced = 0;
      static const bool trace = [] {
        const char* value = std::getenv("AURORA_STARLET_TRACE");
        return value && *value;
      }();
      static unsigned texgens = 0, stages = 0;
      if (trace && texgens < 4 && std::strstr(e.what(), "reserved texgen")) {
        ++texgens;
        std::fprintf(stderr, "[starlet-trace] texgens %u:", state.xf(0x103f));
        for (unsigned i = 0; i < 8; ++i) std::fprintf(stderr, " %05x/%03x", state.xf(0x1040 + i), state.xf(0x1050 + i));
        std::fprintf(stderr, "\n");
      }
      if (trace && stages < 4 && std::strstr(e.what(), "last TEV stage")) {
        ++stages;
        const unsigned count = ((state.bp(0) >> 10) & 15) + 1;
        std::fprintf(stderr, "[starlet-trace] tev stages %u last color %06x alpha %06x prev color %06x alpha %06x\n", count,
                     state.bp(0xc0 + 2 * (count - 1)), state.bp(0xc1 + 2 * (count - 1)),
                     count > 1 ? state.bp(0xc0 + 2 * (count - 2)) : 0, count > 1 ? state.bp(0xc1 + 2 * (count - 2)) : 0);
      }
      if (trace && traced < 6 && std::strstr(e.what(), "reserved sampler")) {
        ++traced;
        for (unsigned map = 0; map < 8; ++map) {
          const unsigned base = (map < 4 ? 0x80 : 0xa0) + map % 4;
          std::fprintf(stderr, "[starlet-trace] rejected draw map %u words %06x %06x %06x %06x %06x %06x\n", map,
                       state.bp(base), state.bp(base + 4), state.bp(base + 8), state.bp(base + 12), state.bp(base + 16),
                       state.bp(base + 20));
        }
      }
    }
    return true;
  }
  bool bp_write(const starlet::gx::State&, std::uint8_t, std::uint32_t) override { return true; }
  bool invalidate_vertices() override { return true; }
  bool host_command(const starlet::gx::State&, starlet::gx::ByteView input, std::size_t& consumed) override {
    return stream->host_command(input, consumed);
  }
  bool filter_bp(const starlet::gx::State&, std::uint8_t address, std::uint32_t& value) override {
    return stream->filter_bp(address, value);
  }
  AuroraStream* stream = nullptr;
  std::uint64_t draws = 0;

private:
  starlet::gx::GlesRenderer& renderer_;
  Failures& failures_;
};

class Efb final : public EfbTarget {
public:
  Efb(starlet::gx::GlesRenderer& renderer, Failures& failures) : renderer_(renderer), failures_(failures) {}
  const DrawSink* sink = nullptr;
  void copy_texture(const starlet::gx::TextureCopy& copy, std::uint8_t* destination, std::size_t capacity,
                    std::uint32_t address) override {
    if (sink && sink->tracing) {
      std::fprintf(stderr, "[starlet-trace] copy %08x after draw %u\n", address, sink->frame_draw);
    }
    try {
      renderer_.copy_texture_resident(copy, destination, capacity, address);
    } catch (const std::exception& e) {
      failures_.note(e.what());
    }
  }

  void release(std::uint32_t address, std::size_t size) override {
    try {
      renderer_.release_resident(address, size);
    } catch (const std::exception& e) {
      failures_.note(e.what());
    }
  }

  void begin_offscreen() override {
    if (sink && sink->tracing) {
      std::fprintf(stderr, "[starlet-trace] offscreen begin after draw %u\n", sink->frame_draw);
    }
    try {
      renderer_.begin_offscreen();
    } catch (const std::exception& e) {
      failures_.note(e.what());
    }
  }

  void end_offscreen() override {
    if (sink && sink->tracing) {
      std::fprintf(stderr, "[starlet-trace] offscreen end after draw %u\n", sink->frame_draw);
    }
    try {
      renderer_.end_offscreen();
    } catch (const std::exception& e) {
      failures_.note(e.what());
    }
  }

  void request_depth() override {
    try {
      promote_depth();
      if (pending_depth_ < 0) {
        pending_depth_ = renderer_.request_depth_readback();
      }
    } catch (const std::exception& e) {
      failures_.note(e.what());
    }
  }

  // Answers GXPeekZ from the latest readback that has arrived, one frame behind the request
  // like Aurora's own renderer, so the game never waits for the GPU.
  bool peek_depth(int x, int y, std::uint32_t& value) {
    try {
      promote_depth();
    } catch (const std::exception& e) {
      failures_.note(e.what());
    }
    return latest_depth_ >= 0 && renderer_.depth_readback_value(latest_depth_, x, y, value);
  }

private:
  void promote_depth() {
    std::uint32_t value = 0;
    if (pending_depth_ < 0 || !renderer_.depth_readback_value(pending_depth_, 0, 0, value)) {
      return;
    }
    if (latest_depth_ >= 0) {
      renderer_.release_depth_readback(latest_depth_);
    }
    latest_depth_ = pending_depth_;
    pending_depth_ = -1;
  }

  starlet::gx::GlesRenderer& renderer_;
  Failures& failures_;
  int pending_depth_ = -1, latest_depth_ = -1;
};

starlet::gx::Limits decoder_limits() {
  starlet::gx::Limits limits;
  const char* merge = std::getenv("STARLET_MERGE");
  limits.merge_primitives = !(merge && *merge == '0');
  AuroraStream::configure(limits);
  return limits;
}

std::string data_directory() {
  const char* base = std::getenv("XDG_DATA_HOME");
  std::string path = std::string(base && *base ? base : ".") + "/TwilitRealm";
  mkdir(path.c_str(), 0755);
  path += "/Dusklight";
  mkdir(path.c_str(), 0755);
  path += "/starlet";
  mkdir(path.c_str(), 0755);
  return path;
}

// Pages written through the data-cache hooks this frame, and texture pointers seen rewritten
// while in use; both decide which texture loads are copied (texture_data).
class TextureWrites {
public:
  static constexpr unsigned page_bits = 12;
  static constexpr std::size_t pool_bytes = 4 << 20;

  TextureWrites() : pool_(static_cast<std::uint8_t*>(std::aligned_alloc(32, pool_bytes))) {}
  const std::uint8_t* pool() const { return pool_; }

  void note(const void* pointer, std::size_t size) {
    const auto begin = reinterpret_cast<std::uintptr_t>(pointer) >> page_bits;
    const auto end = (reinterpret_cast<std::uintptr_t>(pointer) + size - 1) >> page_bits;
    std::lock_guard<std::mutex> lock(mutex_);
    ++notes;
    for (auto page = begin; page <= end && page - begin < 4096; ++page) pages_.insert(page);
  }

  const void* load(const void* data, std::size_t size, const HostMemory& memory) {
    ++loads;
    if (!data || !size || memory.copy_destination(data)) return data;
    const auto at = reinterpret_cast<std::uintptr_t>(data);
    bool written = volatile_.count(data) != 0;
    if (!written) {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto page = at >> page_bits; page <= (at + size - 1) >> page_bits && !written; ++page) written = pages_.count(page);
    }
    if (!written) return data;
    volatile_.insert(data);
    const std::size_t offset = (used_ + 31) & ~std::size_t{31};
    if (size > pool_bytes - offset) {
      ++overflows;
      return data;
    }
    std::memcpy(pool_ + offset, data, size);
    used_ = offset + size;
    ++copies;
    copied_bytes += size;
    return pool_ + offset;
  }

  // Main thread, after the frame's FIFO drained: its copies have been decoded.
  void end_frame() {
    used_ = 0;
    std::lock_guard<std::mutex> lock(mutex_);
    pages_.clear();
  }

  std::uint64_t copies = 0, copied_bytes = 0, overflows = 0, notes = 0, loads = 0;

private:
  std::uint8_t* pool_;
  std::size_t used_ = 0;
  std::mutex mutex_;
  std::unordered_set<std::uintptr_t> pages_;
  std::unordered_set<const void*> volatile_;
};

TextureWrites& texture_writes() {
  static TextureWrites writes;
  return writes;
}

struct Backend {
  starlet::gx::EfbLayout efb;
  int frame_width; // The game's frame; the EFB is always 640 wide.
  std::unique_ptr<starlet::gx::GlesRenderer> renderer;
  Failures failures;
  HostMemory memory;
  DrawSink sink;
  starlet::gx::Decoder decoder;
  Efb efb_target;
  AuroraStream stream;
  bool frame_started = false;
  std::atomic<bool> dump_pending{false};
  std::atomic<bool> drawn{false};
  bool reported = false;
  std::uint64_t frames = 0, feed_us = 0;
  starlet::gx::GlesDirectStats last_direct;
  std::uint64_t last_frames = 0, last_feed_us = 0, last_gl_us = 0, last_draws = 0;
  std::chrono::steady_clock::time_point last_report = std::chrono::steady_clock::now();

  Backend(starlet::gx::EfbLayout layout, int width, std::unique_ptr<starlet::gx::GlesRenderer> created)
  : efb(layout)
  , frame_width(width)
  , renderer(std::move(created))
  , memory(MEM1Start, static_cast<std::size_t>(static_cast<std::uint8_t*>(MEM1End) - static_cast<std::uint8_t*>(MEM1Start)))
  , sink(*renderer, failures)
  , decoder(memory, sink, decoder_limits(), layout)
  , efb_target(*renderer, failures)
  , stream(memory, decoder, efb_target) {
    efb_target.sink = &sink;
    sink.stream = &stream;
    memory.map_region(texture_writes().pool(), TextureWrites::pool_bytes);
    memory.set_snapshot_pool(texture_writes().pool(), TextureWrites::pool_bytes);
    if (const char* dump = std::getenv("AB_DUMP_TEXTURE")) {
      sink.dump_texture = static_cast<std::uint32_t>(std::strtoul(dump, nullptr, 16));
    }
    if (const char* skip = std::getenv("AB_SKIP_TEXTURE")) {
      for (char* end = nullptr; *skip; skip = *end == ',' ? end + 1 : end) {
        const auto value = std::strtoul(skip, &end, 16);
        if (end == skip) break;
        sink.skip_textures.push_back(static_cast<std::uint32_t>(value));
      }
    }
    if (const char* skip = std::getenv("AB_SKIP_DRAWS")) {
      unsigned first = 0, end = 0;
      if (std::sscanf(skip, "%u-%u", &first, &end) == 2) {
        sink.skip_first = first;
        sink.skip_end = end;
      }
    }
  }

  // Aurora's GXCopyDisp does not run; Aurora clears colour, alpha and depth to the copy-clear
  // values when a frame begins, whatever the update masks, and the game relies on it.
  void clear_efb() {
    try {
      auto clear = starlet::gx::plan_copy_clear(decoder.state(), {0, 0, frame_width, efb.height});
      clear.color_write = true;
      clear.alpha_write = clear.rgba6;
      clear.depth_write = true;
      renderer->clear_efb(clear);
    } catch (const std::exception& e) {
      failures.note(e.what());
    }
  }

  std::chrono::steady_clock::time_point created = std::chrono::steady_clock::now();
  double trace_at = [] {
    const char* value = std::getenv("AB_DRAW_TRACE");
    return value && *value ? std::atof(value) : -1.0;
  }();
  // AB_TRACE_DEMO=index:frame traces the frame that shows that cutscene frame.
  std::pair<unsigned, unsigned> trace_demo = [] {
    unsigned index = 0, frame = 0;
    const char* value = std::getenv("AB_TRACE_DEMO");
    if (!value || std::sscanf(value, "%u:%u", &index, &frame) != 2 || frame == 0) {
      return std::pair<unsigned, unsigned>{0, 0};
    }
    return std::pair<unsigned, unsigned>{index, frame};
  }();

  bool demo_trace_due() {
    unsigned index = 0, frame = 0;
    if (!trace_demo.first || !aurora_bench_demo_position(&index, &frame)) {
      return false;
    }
    if (index != trace_demo.first || frame + 1 != trace_demo.second) {
      return false;
    }
    trace_demo = {0, 0};
    return true;
  }

  void trace_frame_begin() {
    sink.frame_draw = 0;
    if (demo_trace_due() ||
        (trace_at >= 0 && std::chrono::duration<double>(std::chrono::steady_clock::now() - created).count() >= trace_at)) {
      sink.tracing = true;
      stream.trace_copies = true;
      trace_at = -1;
    }
  }

  void trace_frame_end() {
    if (!sink.tracing) {
      return;
    }
    sink.tracing = false;
    stream.trace_copies = false;
    if (FILE* out = std::fopen("ab-draws.txt", "w")) {
      std::fprintf(out, "count prim pos fmt comp mtx tex stride row ns bytes outcome bp xfr xfm gap array fp source runs total host gen0 blend genmode image0 tevc teva index address0 address1 chan0c chan1c chan0a chan1a colors scis0 scis1 scisoff vp_sx vp_sy vp_ox vp_oy hits materialized uploads\n");
      for (const auto& r : sink.trace) {
        std::fprintf(out, "%u %02x %u %u %u %u %u %u %u %u %u %c %llu %llu %llu %llu %x %x %lx %u %u %u %u %06x %06x %06x %06x %06x %u %08x %08x %04x %04x %04x %04x %x %06x %06x %06x %g %g %g %g %u %u %u\n", r.count, r.primitive, r.position, r.format,
                     r.components, r.explicit_matrices, r.textures, r.stride, r.row, r.ns, r.bytes, r.outcome,
                     (unsigned long long)r.bp, (unsigned long long)r.xf_registers, (unsigned long long)r.xf_memory,
                     (unsigned long long)r.gap_ns, r.array, r.fingerprint, (unsigned long)r.source, r.runs, r.total, r.host_order, r.generation_zero, r.blend, r.genmode, r.image0,
                     r.tev_color, r.tev_alpha, r.index, r.address0, r.address1, r.channels[0], r.channels[1], r.channels[2], r.channels[3], r.lights_used, r.scissor0, r.scissor1, r.scissor_offset, r.viewport[0], r.viewport[1], r.viewport[3], r.viewport[4], r.resident_hits, r.materialized, r.uploads);
      }
      std::fclose(out);
    }
    Log.info("[starlet] traced {} draws", sink.trace.size());
    sink.trace.clear();
    dump_pending = true;
  }

  StreamStats last_stream{};
  void report() {
    const auto now = std::chrono::steady_clock::now();
    if (now - last_report < std::chrono::seconds(5)) {
      return;
    }
    last_report = now;
    const auto& s = stream.stats();
    const auto r = renderer->stats();
    const auto& d = r.direct;
    const double n = std::max<double>(1, double(frames - last_frames));
    const auto gl_us = gl_task_us.load();
    Log.info("[starlet] per frame: gx_draws={:.0f} recorded={:.0f} batched={:.0f} zero_area={:.0f} segments={:.1f} "
             "submissions={:.1f} geometry_hits={:.0f} misses={:.0f} validated_kb={:.0f} texture_uploads={:.1f} "
             "texture_hash_kb={:.0f} programs_missed={:.1f} unready={:.0f} culled={:.0f} feed_ms={:.1f} gl_ms={:.1f} resident_copies={:.2f} resident_hits={:.2f} materialized={:.2f}",
             (sink.draws - last_draws) / n, (d.draws - last_direct.draws) / n, (d.batched_draws - last_direct.batched_draws) / n,
             (d.zero_area - last_direct.zero_area) / n, (d.segments - last_direct.segments) / n,
             (d.submissions - last_direct.submissions) / n, (d.geometry_hits - last_direct.geometry_hits) / n,
             (d.geometry_misses - last_direct.geometry_misses) / n,
             (d.geometry_validated_bytes - last_direct.geometry_validated_bytes) / n / 1024,
             (d.texture_uploads - last_direct.texture_uploads) / n, (d.texture_hash_bytes - last_direct.texture_hash_bytes) / n / 1024,
             (d.program_misses - last_direct.program_misses) / n, (d.unready_draws - last_direct.unready_draws) / n,
             (d.culled_draws - last_direct.culled_draws) / n, (feed_us - last_feed_us) / n / 1000,
             (gl_us - last_gl_us) / n / 1000, (d.resident_copies - last_direct.resident_copies) / n,
             (d.resident_hits - last_direct.resident_hits) / n, (d.materialized - last_direct.materialized) / n);
    Log.info("[starlet] stream per frame: aurora={:.0f} decoder_feeds={:.0f} drains={:.1f}",
             (s.aurora_commands - last_stream.aurora_commands) / n, (s.decoder_feeds - last_stream.decoder_feeds) / n,
             (s.drains - last_stream.drains) / n);
    last_stream = s;
    last_direct = d; last_frames = frames; last_feed_us = feed_us; last_gl_us = gl_us; last_draws = sink.draws;
    Log.info("[starlet] totals: frames={} rejected={} copies={} expanded={} ignored={} unmapped={} repaired={} "
             "failed_copies={} resized_copies={} texture_snapshots={} ({} KB, {} overflows, {} notes, {} loads) shaders={}{}",
             frames, failures.total(), s.copies, s.expanded_draws, s.ignored, s.unmapped, s.repaired, s.failed_copies,
             s.resized_copies, texture_writes().copies, texture_writes().copied_bytes / 1024, texture_writes().overflows,
             texture_writes().notes, texture_writes().loads, r.shader_compiles, failures.summary());
  }
};

std::atomic<Backend*> instance{nullptr};
std::once_flag created;

Backend* backend() {
  std::call_once(created, [] {
    const auto size = gx::logical_fb_size();
    starlet::gx::EfbLayout layout;
    layout.height = static_cast<int>(size.y);
    if (!layout.valid() || size.x == 0 || size.x > starlet::gx::EfbLayout::width) {
      Log.error("Starlet needs an EFB frame of at most 640x528; the game uses {}x{}", size.x, size.y);
      return;
    }
    starlet::gx::GlesLimits limits;
    limits.efb = layout;
    limits.direct.shading = starlet::gx::DirectShading::fast;
    // Aurora's own renderer clips at the viewport; Twilight Princess's scissors reach past it.
    limits.direct.guard_band = starlet::gx::GuardBand::clip_to_viewport;
    limits.direct.program_cache = data_directory();
    limits.direct.program_lists = {limits.direct.program_cache + "/programs.list"};
    std::unique_ptr<starlet::gx::GlesRenderer> renderer;
    std::string error;
    gfx::render_worker::enqueue_work([&] {
      try {
        renderer = std::make_unique<starlet::gx::GlesRenderer>(limits);
        renderer->start_submission_on([](std::function<void()> task) {
          gfx::render_worker::enqueue_work([task = std::move(task)] {
            clear_aurora_errors();
            const auto start = std::chrono::steady_clock::now();
            task();
            gl_task_us += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
          });
        });
      } catch (const std::exception& e) {
        error = e.what();
        renderer.reset();
      }
    });
    gfx::render_worker::synchronize();
    if (!renderer) {
      Log.error("Starlet renderer failed to start: {}", error);
      return;
    }
    renderer->adopt_thread();
    instance.store(new Backend(layout, static_cast<int>(size.x), std::move(renderer)));
    Log.info("Starlet draws the GX stream: frame {}x{}", size.x, layout.height);
  });
  return instance.load();
}
} // namespace

bool peek_depth(std::uint16_t x, std::uint16_t y, std::uint32_t& value) {
  auto* b = instance.load();
  return b && b->efb_target.peek_depth(x, y, value);
}

bool enabled() noexcept {
  static const bool on = [] {
    const char* value = std::getenv("AURORA_RENDERER");
    return value && std::strcmp(value, "starlet") == 0;
  }();
  return on;
}

// Development: AB_DUMP_FIFO writes a drained buffer to ab-fifo.bin for offline replay,
// after CP, XF and BP writes that restore the decoder state it starts from. Layout: u32 prologue
// size, prologue, drained bytes.
void dump_fifo(const starlet::gx::State& state, const std::uint8_t* data, std::size_t size) {
  std::vector<std::uint8_t> prologue;
  auto put = [&](std::uint32_t value, int bytes) {
    for (int i = bytes - 1; i >= 0; --i) prologue.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
  };
  for (unsigned a = 0x20; a <= 0xbf; ++a) {
    if (a == 0x20 || a == 0x30 || a == 0x40 || a == 0x50 || a == 0x60 || (a >= 0x70 && a <= 0x97 && (a & 15) < 8) || a >= 0xa0) {
      put(0x08, 1); put(a, 1); put(state.cp(static_cast<std::uint8_t>(a)), 4);
    }
  }
  for (unsigned a = 0; a < 0x1058; a += 16) {
    const unsigned count = std::min(16u, 0x1058 - a);
    put(0x10, 1); put((count - 1) << 16 | a, 4);
    for (unsigned i = 0; i < count; ++i) put(state.xf(static_cast<std::uint16_t>(a + i)), 4);
  }
  for (unsigned a = 0; a < 0xfe; ++a) {
    if ((a >= 0x45 && a <= 0x4b) || a == 0x51 || a == 0x52 || (a >= 0x64 && a <= 0x67) || a == 0x0f) continue;
    put(0x61, 1); put(a << 24 | (state.bp(static_cast<std::uint8_t>(a)) & 0xffffff), 4);
  }
  if (FILE* out = std::fopen("ab-fifo.bin", "wb")) {
    const std::uint8_t header[4] = {static_cast<std::uint8_t>(prologue.size() >> 24), static_cast<std::uint8_t>(prologue.size() >> 16),
                                    static_cast<std::uint8_t>(prologue.size() >> 8), static_cast<std::uint8_t>(prologue.size())};
    std::fwrite(header, 1, 4, out);
    std::fwrite(prologue.data(), 1, prologue.size(), out);
    std::fwrite(data, 1, size, out);
    std::fclose(out);
    std::fprintf(stderr, "[starlet] dumped drain of %zu bytes\n", size);
  }
}

void process(const std::uint8_t* data, std::size_t size) {
  auto* b = backend();
  if (!b) {
    return;
  }
  // AB_DUMP_FIFO=cutscene:frame dumps the first drain at or after that cutscene frame.
  static std::pair<unsigned, unsigned> dump_at = [] {
    std::pair<unsigned, unsigned> at{0, 0};
    if (const char* value = std::getenv("AB_DUMP_FIFO")) std::sscanf(value, "%u:%u", &at.first, &at.second);
    return at;
  }();
  unsigned demo = 0, demo_frame = 0;
  if (dump_at.first && aurora_bench_demo_position(&demo, &demo_frame) && demo == dump_at.first && demo_frame >= dump_at.second) {
    dump_fifo(b->decoder.state(), data, size);
    dump_at = {0, 0};
  }
  if (!b->frame_started) {
    b->trace_frame_begin();
    b->clear_efb();
    b->frame_started = true;
  }
  const auto start = std::chrono::steady_clock::now();
  b->memory.begin_feed();
  b->stream.feed(data, size);
  b->feed_us += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
  if (!b->stream.failure().empty() && !b->reported) {
    Log.error("Starlet stopped following the GX stream: {}", b->stream.failure());
    b->reported = true;
  }
}

std::uint64_t feed_microseconds() {
  auto* b = instance.load();
  return b ? b->feed_us : 0;
}

void end_frame() {
  auto* b = instance.load();
  if (!b) {
    return;
  }
  try {
    b->renderer->end_frame();
    b->drawn = true;
  } catch (const std::exception& e) {
    b->failures.note(e.what());
  }
  // Aurora's own passes this frame (UI, overlays) run after Starlet's work on the same
  // context and must not trust their state shadow.
  gfx::render_worker::enqueue_work([] {
    gl::reset_state_cache();
    gl::invalidate_texture_bindings();
  });
  b->trace_frame_end();
  texture_writes().end_frame();
  b->frame_started = false;
  ++b->frames;
  issues::set_frame(b->frames);
  b->report();
}

bool present(std::uint32_t target, std::uint32_t surface_width, std::uint32_t surface_height) {
  auto* b = instance.load();
  if (!b || !b->drawn) {
    return false;
  }
  clear_aurora_errors();
  gl::gl.BindFramebuffer(gl::GL_FRAMEBUFFER, target);
  gl::gl.Disable(gl::GL_SCISSOR_TEST);
  gl::gl.ColorMask(gl::GL_TRUE, gl::GL_TRUE, gl::GL_TRUE, gl::GL_TRUE);
  gl::gl.ClearColor(0.f, 0.f, 0.f, 1.f);
  gl::gl.Clear(gl::GL_COLOR_BUFFER_BIT);
  const auto viewport = webgpu::calculate_present_viewport(surface_width, surface_height,
                                                           static_cast<std::uint32_t>(b->frame_width),
                                                           static_cast<std::uint32_t>(b->efb.height));
  try {
    b->renderer->present_into(target, b->frame_width, b->efb.height, static_cast<int>(viewport.left),
                              static_cast<int>(viewport.top), static_cast<int>(viewport.width),
                              static_cast<int>(viewport.height));
  } catch (const std::exception& e) {
    b->failures.note(e.what());
  }
  if (b->dump_pending.exchange(false)) {
    // The traced frame as presented, for comparing a trace with its picture.
    const int w = static_cast<int>(viewport.width), h = static_cast<int>(viewport.height);
    std::vector<std::uint8_t> pixels(std::size_t(w) * h * 4);
    gl::gl.BindFramebuffer(gl::GL_READ_FRAMEBUFFER, target);
    gl::gl.ReadPixels(static_cast<int>(viewport.left), static_cast<int>(surface_height - viewport.top - viewport.height), w, h,
                      gl::GL_RGBA, gl::GL_UNSIGNED_BYTE, pixels.data());
    if (FILE* out = std::fopen("ab-frame.ppm", "wb")) {
      std::fprintf(out, "P6\n%d %d\n255\n", w, h);
      for (int y = h - 1; y >= 0; --y)
        for (int x = 0; x < w; ++x) std::fwrite(pixels.data() + (std::size_t(y) * w + x) * 4, 1, 3, out);
      std::fclose(out);
    }
  }
  gl::gl.BindFramebuffer(gl::GL_FRAMEBUFFER, target);
  gl::reset_state_cache();
  gl::invalidate_texture_bindings();
  return true;
}

void shutdown() {
  auto* b = instance.exchange(nullptr);
  if (!b) {
    return;
  }
  try {
    b->renderer->stop_submission();
  } catch (const std::exception&) {
  }
  // GL objects die on the thread that owns the context.
  gfx::render_worker::enqueue_work([b] {
    b->renderer->adopt_thread();
    delete b;
  });
  gfx::render_worker::synchronize();
}

void note_write(const void* pointer, std::size_t size) {
  if (!enabled() || !pointer || !size) {
    return;
  }
  texture_writes().note(pointer, size);
  if (auto* b = instance.load()) {
    b->memory.note_write(pointer, size);
  }
}

const void* texture_data(const void* data, std::size_t size) {
  auto* b = instance.load();
  return b ? texture_writes().load(data, size, b->memory) : data;
}

void note_display_list(const void* data, std::size_t size) {
  auto* b = instance.load();
  if (!b || !size || !b->memory.in_arena(data, size)) {
    return;
  }
  gx::fifo::write_u8(GX_AURORA);
  gx::fifo::write_u16(list_source_command);
  gx::fifo::write_u64(reinterpret_cast<std::uintptr_t>(data));
  gx::fifo::write_u32(static_cast<std::uint32_t>(size));
  gx::fifo::write_u64(b->memory.stamp(data, size));
}

} // namespace aurora::starlet_backend

extern "C" void aurora_starlet_note_write(const void* pointer, unsigned size) {
  aurora::starlet_backend::note_write(pointer, size);
}
