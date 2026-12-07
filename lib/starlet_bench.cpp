// A/B bench helpers for short device runs, driven by environment variables:
//   AB_SAMPLE=from:len:hz  samples the main thread (and Starlet's GL thread with AB_SAMPLE_WORKER=1)
//                          with a SIGPROF timer and writes ab-samples.txt in the working directory
//   AB_CAPTURE_FRAMES=n[,n...] writes the game picture presented after sim tick n to
//                          ab-frame-n.ppm, before UI overlays: the same moment under either renderer
//                          when the sim is locked to frames (one tick per frame)
#include <starlet_backend/backend.hpp>

#include <GLES3/gl31.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <link.h>
#include <map>
#include <pthread.h>
#include <string>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;

constexpr int max_frames = 24;
struct Record {
  std::uint32_t thread;
  std::uint32_t count;
  std::uintptr_t frames[max_frames];
};

struct Thread {
  pid_t tid = 0;
  std::uintptr_t stack_lo = 0, stack_hi = 0;
  timer_t timer{};
  bool armed = false;
};

constexpr std::size_t capacity = 1 << 15;
Record* records = nullptr;
std::atomic<std::size_t> next_record{0};
Thread threads[2];

bool started = false, sampling = false, finished = false;
std::vector<unsigned> capture_frames;
std::size_t next_capture = 0;
unsigned sim_ticks = 0;
// AB_CAPTURE_DEMO=index:frame,... captures cutscene frames: the attract sequence starts each
// cutscene after asynchronous loads, so its sim tick varies between runs but its frames do not.
std::vector<std::pair<unsigned, unsigned>> capture_demos;
unsigned demo_index = 0;
int demo_mode = 0;
unsigned demo_frame = 0;
std::atomic<unsigned> capture_tag{0};
std::atomic<bool> gl_thread_known{false};
Clock::time_point origin;
double sample_from = 0, sample_length = 0;
int sample_hz = 0;
bool sample_worker = false;

void handler(int, siginfo_t* info, void* context) {
  const auto index = next_record.fetch_add(1, std::memory_order_relaxed);
  if (index >= capacity) {
    return;
  }
  const auto* uc = static_cast<const ucontext_t*>(context);
  const unsigned thread = static_cast<unsigned>(info->si_value.sival_int) & 1;
  Record& r = records[index];
  r.thread = thread;
  r.frames[0] = uc->uc_mcontext.pc;
  r.frames[1] = uc->uc_mcontext.regs[30];
  std::uint32_t n = 2;
  std::uintptr_t fp = uc->uc_mcontext.regs[29];
  const auto lo = threads[thread].stack_lo, hi = threads[thread].stack_hi;
  while (n < max_frames && fp >= lo && fp + 16 <= hi && (fp & 15) == 0) {
    const auto* frame = reinterpret_cast<const std::uintptr_t*>(fp);
    const std::uintptr_t caller = frame[0], ret = frame[1];
    if (!ret) {
      break;
    }
    r.frames[n++] = ret;
    if (caller <= fp) {
      break;
    }
    fp = caller;
  }
  r.count = n;
}

void current_stack(Thread& t) {
  t.tid = static_cast<pid_t>(syscall(SYS_gettid));
  pthread_attr_t attr;
  if (pthread_getattr_np(pthread_self(), &attr) == 0) {
    void* base = nullptr;
    std::size_t size = 0;
    pthread_attr_getstack(&attr, &base, &size);
    t.stack_lo = reinterpret_cast<std::uintptr_t>(base);
    t.stack_hi = t.stack_lo + size;
    pthread_attr_destroy(&attr);
  }
}

void arm(unsigned index) {
  Thread& t = threads[index];
  sigevent event{};
  event.sigev_notify = SIGEV_THREAD_ID;
  event._sigev_un._tid = t.tid;
  event.sigev_signo = SIGPROF;
  event.sigev_value.sival_int = static_cast<int>(index);
  if (timer_create(CLOCK_MONOTONIC, &event, &t.timer) != 0) {
    std::fprintf(stderr, "[ab-sample] timer_create failed for thread %u\n", index);
    return;
  }
  itimerspec spec{};
  spec.it_interval.tv_nsec = 1000000000L / sample_hz;
  // Offsets the worker's timer by half a period from the main thread's.
  spec.it_value.tv_nsec = spec.it_interval.tv_nsec / (index ? 2 : 1);
  timer_settime(t.timer, 0, &spec, nullptr);
  t.armed = true;
}

void start_sampling() {
  records = static_cast<Record*>(std::calloc(capacity, sizeof(Record)));
  struct sigaction action{};
  action.sa_sigaction = handler;
  action.sa_flags = SA_SIGINFO | SA_RESTART;
  sigemptyset(&action.sa_mask);
  sigaction(SIGPROF, &action, nullptr);
  current_stack(threads[0]);
  arm(0);
  if (sample_worker && gl_thread_known.load(std::memory_order_acquire)) {
    arm(1);
  }
  sampling = true;
  std::fprintf(stderr, "[ab-sample] sampling at %d Hz for %.1f s\n", sample_hz, sample_length);
}

struct Module {
  std::uintptr_t base = 0, end = 0;
};

int find_executable(dl_phdr_info* info, std::size_t, void* data) {
  auto* module = static_cast<Module*>(data);
  if (info->dlpi_name && info->dlpi_name[0]) {
    return 0;
  }
  module->base = info->dlpi_addr;
  for (int i = 0; i < info->dlpi_phnum; ++i) {
    const auto& ph = info->dlpi_phdr[i];
    if (ph.p_type == PT_LOAD) {
      module->end = std::max<std::uintptr_t>(module->end, info->dlpi_addr + ph.p_vaddr + ph.p_memsz);
    }
  }
  return 1;
}

void finish_sampling() {
  for (auto& t : threads) {
    if (t.armed) {
      timer_delete(t.timer);
      t.armed = false;
    }
  }
  signal(SIGPROF, SIG_IGN);
  sampling = false;
  Module exe;
  dl_iterate_phdr(find_executable, &exe);
  const auto count = std::min(next_record.load(), capacity);
  FILE* out = std::fopen("ab-samples.txt", "w");
  if (!out) {
    return;
  }
  std::fprintf(out, "base %lx end %lx hz %d samples %zu\n", static_cast<unsigned long>(exe.base),
               static_cast<unsigned long>(exe.end), sample_hz, count);
  std::map<std::uintptr_t, std::string> libraries;
  for (std::size_t i = 0; i < count; ++i) {
    const Record& r = records[i];
    std::fprintf(out, "%u", r.thread);
    for (std::uint32_t f = 0; f < r.count; ++f) {
      const auto pc = r.frames[f];
      if (pc >= exe.base && pc < exe.end) {
        std::fprintf(out, " %lx", static_cast<unsigned long>(pc - exe.base));
      } else {
        std::fprintf(out, " L%lx", static_cast<unsigned long>(pc));
        libraries.emplace(pc, std::string{});
      }
    }
    std::fputc('\n', out);
  }
  for (auto& [pc, name] : libraries) {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_fname) {
      const char* file = std::strrchr(info.dli_fname, '/');
      std::fprintf(out, "lib %lx %s:%s\n", static_cast<unsigned long>(pc), file ? file + 1 : info.dli_fname,
                   info.dli_sname ? info.dli_sname : "?");
    } else {
      std::fprintf(out, "lib %lx ?\n", static_cast<unsigned long>(pc));
    }
  }
  std::fclose(out);
  std::fprintf(stderr, "[ab-sample] wrote %zu samples\n", count);
}

void start() {
  started = true;
  origin = Clock::now();
  if (const char* frames = std::getenv("AB_CAPTURE_FRAMES")) {
    for (const char* p = frames; *p;) {
      char* end = nullptr;
      const auto frame = std::strtoul(p, &end, 10);
      if (end == p) {
        break;
      }
      capture_frames.push_back(static_cast<unsigned>(frame));
      p = *end == ',' ? end + 1 : end;
    }
    std::sort(capture_frames.begin(), capture_frames.end());
  }
  if (const char* demos = std::getenv("AB_CAPTURE_DEMO")) {
    for (const char* p = demos; *p;) {
      unsigned index = 0, frame = 0;
      int used = 0;
      if (std::sscanf(p, "%u:%u%n", &index, &frame, &used) != 2) {
        break;
      }
      capture_demos.emplace_back(index, frame);
      p += used;
      if (*p == ',') {
        ++p;
      }
    }
  }
  if (const char* sample = std::getenv("AB_SAMPLE")) {
    if (std::sscanf(sample, "%lf:%lf:%d", &sample_from, &sample_length, &sample_hz) != 3 || sample_hz <= 0 ||
        sample_hz > 1000) {
      sample_hz = 0;
    }
    const char* worker = std::getenv("AB_SAMPLE_WORKER");
    sample_worker = worker && *worker == '1';
  }
}

double elapsed() { return std::chrono::duration<double>(Clock::now() - origin).count(); }
} // namespace

// Main thread, once per presented frame.
extern "C" void aurora_bench_frame() {
  if (!started) {
    start();
  }

  if (!sample_hz || finished) {
    return;
  }
  const double now = elapsed();
  if (!sampling && now >= sample_from) {
    start_sampling();
  } else if (sampling && now >= sample_from + sample_length) {
    finish_sampling();
    finished = true;
  }
}

// Main thread, after each committed sim tick.
extern "C" void aurora_bench_sim_tick() {
  if (!started) {
    start();
  }
  ++sim_ticks;
  if (next_capture < capture_frames.size() && sim_ticks >= capture_frames[next_capture]) {
    capture_tag = capture_frames[next_capture++];
  }
}

extern "C" unsigned aurora_bench_ticks() { return sim_ticks; }

// The cutscene and frame of the last committed sim tick; the frame drawn next shows frame + 1.
extern "C" bool aurora_bench_demo_position(unsigned* index, unsigned* frame) {
  *index = demo_index;
  *frame = demo_frame;
  return demo_mode != 0;
}

// Main thread, after each committed sim tick, with the game's cutscene mode and frame.
extern "C" void aurora_bench_demo(int mode, unsigned frame) {
  if (mode != 0 && demo_mode == 0) {
    ++demo_index;
    std::fprintf(stderr, "[ab-demo] cutscene %u starts at tick %u\n", demo_index, sim_ticks);
  } else if (mode == 0 && demo_mode != 0) {
    std::fprintf(stderr, "[ab-demo] cutscene %u ends at tick %u frame %u\n", demo_index, sim_ticks, frame);
  }
  demo_mode = mode;
  if (mode != 0 && frame != demo_frame && frame % 100 == 0) {
    // Under LOCKSTEP every presented frame is one sim tick, so the time between these marks
    // is the full cost of drawing the same cutscene frames.
    std::fprintf(stderr, "[ab-demo-time] cutscene %u frame %u t=%.3f feed=%.3f\n", demo_index, frame, elapsed(),
                 aurora::starlet_backend::feed_microseconds() / 1e6);
  }
  demo_frame = frame;
  if (mode == 0) {
    return;
  }
  for (auto it = capture_demos.begin(); it != capture_demos.end(); ++it) {
    if (it->first == demo_index && it->second == frame) {
      capture_tag = demo_index * 100000 + frame;
      capture_demos.erase(it);
      break;
    }
  }
}

// Main thread, as the frame drawn after the requesting sim tick is submitted.
extern "C" unsigned aurora_bench_take_capture() { return capture_tag.exchange(0); }

// Starlet's GL thread, after each frame is drawn into framebuffer and before overlays.
extern "C" void aurora_bench_present(unsigned framebuffer, unsigned width, unsigned height, unsigned tag) {
  if (!gl_thread_known.load(std::memory_order_relaxed)) {
    current_stack(threads[1]);
    gl_thread_known.store(true, std::memory_order_release);
  }
  if (!tag || !width || !height) {
    return;
  }
  std::vector<std::uint8_t> pixels(std::size_t(width) * height * 4);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
  glReadPixels(0, 0, static_cast<int>(width), static_cast<int>(height), GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
  char name[64];
  std::snprintf(name, sizeof name, "ab-frame-%u.ppm", tag);
  if (FILE* out = std::fopen(name, "wb")) {
    std::fprintf(out, "P6\n%u %u\n255\n", width, height);
    for (unsigned y = height; y-- > 0;)
      for (unsigned x = 0; x < width; ++x) std::fwrite(pixels.data() + (std::size_t(y) * width + x) * 4, 1, 3, out);
    std::fclose(out);
  }
}
