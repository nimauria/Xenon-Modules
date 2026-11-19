// AC6 frame pacing and per-scene input, as Xenon instruction hooks.
//
// Frame rate. The game keeps its frame rate in a struct at 0x827BE1F0:
//   +0  frames per second      +4  vblank rate (60)
//   +8  0                      +12 vblanks per frame (1, 2 or 3)
// Each scene sets it - SetFrameInterval (0x82332680, stores +12 and +0 =
// 60 / interval), SetFrameRate (0x823326A0, stores +0 and +12 = 60 / fps) or
// the boot default (0x823327D0, 60 fps) - and every path then calls
// ApplyFrameRate (0x82332138), which turns +12 into the D3D present interval
// ([device+13580]: 1 -> ONE, 2 -> TWO, 3 -> THREE).
//
// Missions and in-engine cutscenes run at 30 (interval 2). The front end the
// game returns to after a cutscene - briefing, hangar, debriefing - asks for
// 60, but its scripted animation, map motion and narration advance a fixed
// step per frame: at 60 they all play twice as fast, the narration lines
// start on top of each other and the music cues with them. Held at the
// cadence the rest of the game runs at, they play at the intended speed.
// ac6FrameRateHoldHook runs at ApplyFrameRate's entry and turns a request
// for 60 into 30 before the function reads it - +0 included, so the
// animation player, which steps animation_fps / +0 per frame, stays
// consistent.
//
// Input. On a keyboard the menus and the aircraft need different layouts:
// WASD moves a cursor in a menu but throttles and rolls in flight (the Ace
// Combat 7 PC layout). The module input profile (input/input.json) defines a
// "menu" and a "flight" context; the hooks select between them through
// Xenon's module services. ac6FlightInputHook runs where the player
// aircraft's per-frame flight update maintains its ground state (0x82233208,
// called only by the player driver, every simulated frame, and not while the
// game is paused), which marks the flight simulation as running;
// ac6PresentTimingHook, on every presented frame, returns to the menu context
// once that has stopped for a quarter of a second (pause menu, cutscene,
// results).
//
// Sites and the flight-heartbeat idea are from sal063/AC6_recomp
// (BSD-3-Clause, src/ac6_backend_fixes/ac6_kbm_input.cpp, ac6_fps_physics_fix.cpp);
// the frame-rate struct and its setters were traced in this executable's
// disassembly. This implementation is Gracemeria's own. Enabled by
// analysis/hooks.json.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>

#include "xenon/cpu/runtime.hpp"

namespace {

using xenon::cpu::ExecutionContext;
using xenon::cpu::GuestAddress;

constexpr GuestAddress kFrameRate = 0x827BE1F0u;
constexpr GuestAddress kFrameRateFps = kFrameRate + 0u;
constexpr GuestAddress kFrameRateBase = kFrameRate + 4u;
constexpr GuestAddress kFrameRateInterval = kFrameRate + 12u;
// The cadence held: vblanks per frame at the console's 60 Hz.
constexpr std::uint32_t kHeldInterval = 2u;

constexpr const char* kFlightContext = "flight";
constexpr const char* kMenuContext = "menu";
constexpr auto kFlightTimeout = std::chrono::milliseconds(250);

using Clock = std::chrono::steady_clock;
std::atomic<Clock::rep> g_last_flight_step{0};
std::atomic<bool> g_flight_context{false};

// Frame-cadence probe (GRACEMERIA_FRAME_PROBE=1): once per host second,
// stderr gets how many times the game's D3DDevice_Swap reached 0x821F05F8,
// how many of those skipped VdSwap ([device+21516] != 0, the branch to
// 0x821F0670), the game's frame-rate struct and present interval, and the
// guest time base's advance - per swap (the frame time the game measures,
// [device+16536] is its previous stamp) and per host second (the time base's
// real rate, 50 MHz on the console). Swaps per second against the frame step
// the game applies tells whether a 2x front end is two game frames per
// presented frame or a clock running fast.
constexpr std::uint32_t kDeviceSwapSkip = 21516u;
constexpr std::uint32_t kDevicePresentInterval = 13580u;
constexpr std::uint32_t kDeviceLastStamp = 16536u;

bool env_flag(const char* name, bool fallback) {
  const char* value = std::getenv(name);
  if (!value || !*value) return fallback;
  return value[0] != '0';
}

struct FrameProbe {
  Clock::time_point window_start{};
  std::uint64_t window_time_base = 0;
  std::uint32_t swaps = 0;
  std::uint32_t skips = 0;
  std::uint64_t stamp_ticks = 0;  // sum of per-swap [device+16536] advances
  std::uint32_t stamp_samples = 0;
  std::uint32_t last_stamp = 0;
};

void sample_frame_probe(ExecutionContext& context) {
  static const bool enabled = env_flag("GRACEMERIA_FRAME_PROBE", false);
  if (!enabled) return;
  static FrameProbe probe;  // the game's one presenting thread runs this hook
  const auto device = static_cast<GuestAddress>(context.state.gpr[31] & 0xFFFFFFFFu);
  const auto now = Clock::now();
  const auto time_base = context.runtime.read_time_base(context.state);
  if (probe.window_start == Clock::time_point{}) {
    probe.window_start = now;
    probe.window_time_base = time_base;
  }
  ++probe.swaps;
  if (context.memory.read32_be(device + kDeviceSwapSkip) != 0u) ++probe.skips;
  const auto stamp = context.memory.read32_be(device + kDeviceLastStamp);
  if (probe.last_stamp != 0u && stamp != probe.last_stamp) {
    probe.stamp_ticks += static_cast<std::uint32_t>(stamp - probe.last_stamp);
    ++probe.stamp_samples;
  }
  probe.last_stamp = stamp;
  const auto elapsed = std::chrono::duration<double>(now - probe.window_start).count();
  if (elapsed < 1.0) return;
  const double tb_rate = static_cast<double>(time_base - probe.window_time_base) / elapsed;
  const double frame_ms = probe.stamp_samples
                              ? (static_cast<double>(probe.stamp_ticks) / probe.stamp_samples) /
                                    (tb_rate > 0.0 ? tb_rate : 50e6) * 1000.0
                              : 0.0;
  std::fprintf(stderr,
               "[Gracemeria] frame-probe: %.2fs swaps=%.1f/s skipped=%u fps_struct=%u interval_struct=%u "
               "present_interval=%u time_base=%.3f MHz game_frame=%.2f ms\n",
               elapsed, probe.swaps / elapsed, probe.skips,
               static_cast<unsigned>(context.memory.read32_be(kFrameRateFps)),
               static_cast<unsigned>(context.memory.read32_be(kFrameRateInterval)),
               static_cast<unsigned>(context.memory.read32_be(device + kDevicePresentInterval)),
               tb_rate / 1e6, frame_ms);
  probe = FrameProbe{};
  probe.window_start = now;
  probe.window_time_base = time_base;
  probe.last_stamp = stamp;
}

// Game-clock probe (GRACEMERIA_CLOCK_PROBE=1). Missions run about twice
// real time while Xenon's clocks measure correct (frame probe above: swaps
// 30/s, time base 50 MHz). The game's frame step comes from 0x821EFCE0:
//   r30 = mftb - [r31+0x4098]           time-base ticks since its last call
//   r3  = KeQueryPerformanceFrequency()
//   r29 = divisor (60 when the caller passes 0)
//   r10 = r3 / r29                      ticks per 1/divisor second
//   r8  = min(r30 * 100 / r10 + 1, 100) the step it applies (0x821EFD64-70)
// (the site sal063/AC6_recomp's ac6DeltaPrecisionHook patches). Read-only:
// at 0x821EFD78, one instruction past the cap, all of them are still live;
// the entry hook records who calls it. Per host second, stderr gets the
// calls, the timer structs (r31) and callers involved, the step's spread,
// how often the cap cut it, the inputs, and the time base's measured rate;
// the first calls are logged one by one. Two calls per frame on one timer,
// or a step computed from a frequency the time base does not run at, would
// each double the game's clock.
std::atomic<bool> g_clock_probe{env_flag("GRACEMERIA_CLOCK_PROBE", false)};

struct ClockProbe {
  struct Count {
    std::uint32_t key = 0;
    std::uint32_t count = 0;
  };
  Clock::time_point window_start{};
  std::uint64_t window_time_base = 0;
  std::uint32_t calls = 0;
  std::uint64_t delta_sum = 0;
  std::uint32_t delta_min = ~0u;
  std::uint32_t delta_max = 0;
  std::uint32_t capped = 0;
  std::uint64_t elapsed_sum = 0;
  std::uint32_t frequency = 0;
  std::uint32_t per_unit = 0;
  std::uint32_t divisor = 0;
  std::array<Count, 6> timers{};   // r31
  std::array<Count, 8> callers{};  // return addresses at the entry
  std::uint32_t entries = 0;
  std::uint32_t logged = 0;  // calls logged one by one
};
std::mutex g_clock_probe_mutex;
ClockProbe g_clock_probe_state;

template <std::size_t N>
void count_into(std::array<ClockProbe::Count, N>& counts, std::uint32_t key) {
  for (auto& slot : counts) {
    if (slot.count != 0u && slot.key == key) {
      ++slot.count;
      return;
    }
  }
  for (auto& slot : counts) {
    if (slot.count == 0u) {
      slot = {key, 1u};
      return;
    }
  }
  ++counts.back().count;  // more distinct keys than slots: folded into the last
}

template <std::size_t N>
std::string format_counts(const std::array<ClockProbe::Count, N>& counts) {
  std::string out;
  char item[32];
  for (const auto& slot : counts) {
    if (slot.count == 0u) continue;
    std::snprintf(item, sizeof(item), "%s%08X:%u", out.empty() ? "" : " ",
                  static_cast<unsigned>(slot.key), static_cast<unsigned>(slot.count));
    out += item;
  }
  return out.empty() ? "-" : out;
}

void select_context(ExecutionContext& context, const char* name) {
  const auto* services = context.runtime.module_services();
  if (!xenon::cpu::module_services_v1_usable(services) || !services->set_input_context) return;
  const auto result = services->set_input_context(services->context, name);
  static std::atomic<bool> reported{false};
  if (result == 1 && !reported.exchange(true))
    std::fprintf(stderr, "[Gracemeria] input: the input profile has no \"%s\" context\n", name);
}

}  // namespace

// ApplyFrameRate (0x82332138) entry.
void ac6FrameRateHoldHook(ExecutionContext& context) {
  // GRACEMERIA_FRAME_HOLD=0 leaves the game's own request (the native-60
  // front-end comparison).
  static const bool hold = env_flag("GRACEMERIA_FRAME_HOLD", true);
  if (!hold) return;
  const auto interval = context.memory.read32_be(kFrameRateInterval);
  if (interval != 0u && interval < kHeldInterval) {
    const auto base = context.memory.read32_be(kFrameRateBase);
    context.memory.write32_be(kFrameRateInterval, kHeldInterval);
    context.memory.write32_be(kFrameRateFps, (base ? base : 60u) / kHeldInterval);
    std::fprintf(stderr,
                 "[Gracemeria] frame rate: the game asked for %u fps (caller 0x%08X); holding %u\n",
                 static_cast<unsigned>((base ? base : 60u) / interval),
                 static_cast<unsigned>(context.state.lr & ~3ull),
                 static_cast<unsigned>((base ? base : 60u) / kHeldInterval));
  }
}

// Player flight update (0x82233208) entry: the flight simulation is running.
void ac6FlightInputHook(ExecutionContext& context) {
  g_last_flight_step.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
  if (!g_flight_context.exchange(true, std::memory_order_relaxed)) select_context(context, kFlightContext);
}

// Game-clock step routine (0x821EFCE0) entry: who asks for a step.
void ac6ClockCallerProbeHook(ExecutionContext& context) {
  if (!g_clock_probe.load(std::memory_order_relaxed)) return;
  std::scoped_lock lock(g_clock_probe_mutex);
  ++g_clock_probe_state.entries;
  count_into(g_clock_probe_state.callers,
             static_cast<std::uint32_t>(context.state.lr & 0xFFFFFFFCu));
}

// Game-clock step routine, 0x821EFD78: the step it computed, and its inputs.
void ac6ClockStepProbeHook(ExecutionContext& context) {
  if (!g_clock_probe.load(std::memory_order_relaxed)) return;
  const auto reg = [&](int n) { return static_cast<std::uint32_t>(context.state.gpr[n]); };
  const auto timer = reg(31);
  const auto step = reg(8), per_unit = reg(10), divisor = reg(29), elapsed = reg(30);
  const auto frequency = reg(3);
  // Uncapped: the step 0x821EFD50-64 computes before the cap at 100.
  const auto uncapped =
      per_unit ? static_cast<std::uint64_t>(elapsed) * 100u / per_unit + 1u : 0u;
  const auto now = Clock::now();
  const auto time_base = context.runtime.read_time_base(context.state);
  std::scoped_lock lock(g_clock_probe_mutex);
  auto& probe = g_clock_probe_state;
  if (probe.window_start == Clock::time_point{}) {
    probe.window_start = now;
    probe.window_time_base = time_base;
  }
  if (probe.logged < 40u) {
    ++probe.logged;
    std::fprintf(stderr,
                 "[Gracemeria] clock-probe call: timer=%08X step=%u uncapped=%llu elapsed=%u "
                 "freq=%u per_unit=%u divisor=%u r28=%u [+4094]=%u [+4098]=%u [+409C]=%u "
                 "[+40A4]=%u thread=%08X\n",
                 timer, step, static_cast<unsigned long long>(uncapped), elapsed, frequency,
                 per_unit, divisor, reg(28),
                 static_cast<unsigned>(context.memory.read32_be(timer + 0x4094u)),
                 static_cast<unsigned>(context.memory.read32_be(timer + 0x4098u)),
                 static_cast<unsigned>(context.memory.read32_be(timer + 0x409Cu)),
                 static_cast<unsigned>(context.memory.read32_be(timer + 0x40A4u)),
                 static_cast<unsigned>(context.state.gpr[13] & 0xFFFFFFFFu));
  }
  ++probe.calls;
  probe.delta_sum += step;
  if (step < probe.delta_min) probe.delta_min = step;
  if (step > probe.delta_max) probe.delta_max = step;
  if (uncapped > step) ++probe.capped;
  probe.elapsed_sum += elapsed;
  probe.frequency = frequency;
  probe.per_unit = per_unit;
  probe.divisor = divisor;
  count_into(probe.timers, timer);
  const auto seconds = std::chrono::duration<double>(now - probe.window_start).count();
  if (seconds < 1.0) return;
  const double tb_rate = static_cast<double>(time_base - probe.window_time_base) / seconds;
  const double calls = probe.calls ? static_cast<double>(probe.calls) : 1.0;
  std::fprintf(stderr,
               "[Gracemeria] clock-probe: %.2fs calls=%.1f/s entries=%.1f/s step mean=%.1f "
               "min=%u max=%u capped=%u elapsed mean=%.0f ticks (%.2f ms at the measured rate) "
               "freq=%u per_unit=%u divisor=%u time_base=%.3f MHz timers=[%s] callers=[%s]\n",
               seconds, probe.calls / seconds, probe.entries / seconds,
               static_cast<double>(probe.delta_sum) / calls, probe.delta_min, probe.delta_max,
               probe.capped, static_cast<double>(probe.elapsed_sum) / calls,
               tb_rate > 0.0 ? static_cast<double>(probe.elapsed_sum) / calls / tb_rate * 1000.0
                             : 0.0,
               probe.frequency, probe.per_unit, probe.divisor, tb_rate / 1e6,
               format_counts(probe.timers).c_str(), format_counts(probe.callers).c_str());
  const auto logged = probe.logged;
  probe = ClockProbe{};
  probe.logged = logged;
  probe.window_start = now;
  probe.window_time_base = time_base;
}

// Present path (0x821F05F8), once per presented frame.
void ac6PresentTimingHook(ExecutionContext& context) {
  sample_frame_probe(context);
  if (!g_flight_context.load(std::memory_order_relaxed)) return;
  const auto last = Clock::time_point(Clock::duration(g_last_flight_step.load(std::memory_order_relaxed)));
  if (Clock::now() - last < kFlightTimeout) return;
  if (g_flight_context.exchange(false, std::memory_order_relaxed)) select_context(context, kMenuContext);
}
