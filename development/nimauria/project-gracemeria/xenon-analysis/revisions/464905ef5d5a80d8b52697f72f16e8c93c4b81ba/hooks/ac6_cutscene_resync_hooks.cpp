// AC6 cutscene audio/video resync.
//
// The in-engine cutscene sequencers - CAce6DemoManager::Exec ("DD",
// 0x82184460) and CX360DemoManagerEM::Exec ("EM", 0x821856F8, the in-mission
// story cutscenes) - advance their timeline by the step their caller passes
// in f1 each rendered frame: the frame's measured time (AC6 US, measured: the
// opening cutscene's 5907 steps summed to 216.37 s over 216.34 s of play, and
// briefing steps were 0.07-0.08 s at its ~13 fps). The soundtrack runs on the
// audio clock, which keeps time through render hitches:
// XAudioGetRenderDriverTic counts consumed samples, underrun silence
// included. Where a step falls short of the time that passed (a hitch the
// caller's timer does not pass on whole), the picture falls behind the sound.
//
// Audio stays the master clock and is never touched. Per Exec call the
// deficit is the audio time since the session's anchor minus the timeline
// time issued (the sum of the steps Exec was given); while it is at least two
// of this frame's steps, Exec runs again from the same inputs, up to
// kMaxExtraTicks extra times per frame - a bounded timeline frame-skip.
//
// Regression: the deficit was counted in ticks of 1/30 s, as if every Exec
// advanced 1/30 s. Below 30 fps each Exec advances more than that, so the
// tick count lagged the audio while the timeline did not, and every catch-up
// call added a whole extra frame of time: the opening cutscene ran 582 extra
// steps (about 19 s ahead of its soundtrack over 216 s) and the briefing and
// hangar, at 13-25 fps, played visibly fast.
//
// Each hook sits at its Exec's first instruction with action "return": it
// runs Exec itself (the hook firing again inside that call sees the
// per-thread guard and lets the original body run), adds the catch-up calls,
// and returns to Exec's caller.
//
// Mechanism and sites are from sal063/AC6_recomp (BSD-3-Clause,
// src/ac6_backend_fixes/ac6_cutscene_resync.cpp), verified against this
// executable's disassembly; this implementation is Gracemeria's own, written
// against Xenon's instruction-hook ABI. Enabled by analysis/hooks.json.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "xenon/cpu/runtime.hpp"

namespace gracemeria::ac6 {
// ac6_guest_call.cpp
bool call_guest_function(xenon::cpu::ExecutionContext& context, xenon::cpu::GuestAddress target,
                         const char* site);
}  // namespace gracemeria::ac6

namespace {

using xenon::cpu::CpuState;
using xenon::cpu::ExecutionContext;
using xenon::cpu::GuestAddress;

constexpr GuestAddress kExecDD = 0x82184460u;
constexpr GuestAddress kExecEM = 0x821856F8u;
// xboxkrnl XAudioGetRenderDriverTic: consumed 48 kHz samples.
constexpr std::uint32_t kRenderDriverTicOrdinal = 0x34C;
constexpr double kSamplesPerSecond = 48000.0;
// A gap this long between Exec calls ends the cutscene session (menus or
// gameplay in between); a real mid-cutscene stall is shorter and keeps it.
constexpr auto kSessionReset = std::chrono::milliseconds(1500);
// Extra ticks per frame, always an even number: holds sync down to
// 30 / (1 + 4) = 6 fps.
//
// The sequencer double-buffers what it hands the renderer, flipping buffers
// on every tick, so the renderer reads the right buffer only when a frame's
// tick count is odd. Three extra ticks (four in all) made it read the other
// one: at a camera cut that buffer still held the previous shot, so cutscenes
// flickered between two shots and characters between two poses. Observed in
// AC6 cutscenes running at 3 fps, which caught up at three extra ticks a
// frame; with catch-up disabled the same scenes stayed on one shot.
constexpr std::int64_t kMaxExtraTicks = 4;

// The catch-up a deficit gets this frame: the largest even count up to the
// cap, so the frame's own tick plus the extras stays odd.
[[nodiscard]] constexpr std::int64_t catch_up_ticks(std::int64_t deficit) noexcept {
  return std::min(deficit, kMaxExtraTicks) & ~std::int64_t{1};
}

// How many of this frame's steps (`step_samples` of audio time each) the
// timeline is behind. A step that is not a positive, finite time measures
// nothing, and nothing is caught up with it.
[[nodiscard]] std::int64_t steps_behind(double deficit_samples, double step_samples) noexcept {
  if (!(step_samples > 0.0) || !std::isfinite(step_samples) || !(deficit_samples > 0.0))
    return 0;
  // A thousandth of a sample absorbs the float rounding in the sums.
  return static_cast<std::int64_t>(std::floor((deficit_samples + 1e-3) / step_samples));
}

struct Session {
  GuestAddress site{};
  std::chrono::steady_clock::time_point last_exec{};
  bool clock_valid{};
  std::uint32_t baseline{};
  // Exec calls since the anchor, and the timeline time they were given (in
  // audio samples): the frame at the anchor is "now", later calls add f1.
  std::uint64_t ticks_issued{};
  double timeline_samples{};
  // Reported when the session ends: what the resync did to this sequence.
  std::uint64_t first_r3{};
  std::uint64_t r3_changes{};
  std::uint64_t catch_up_frames{};
  std::uint64_t extra_ticks{};
  std::int64_t largest_deficit{};
  bool reported_backlog{};
  // The step the caller passes Exec in f1, per frame (catch-up calls repeat
  // it): whether the sequencers tick a fixed amount per call or advance by
  // the frame's measured time decides whether a catch-up call is a tick or a
  // second helping of the same frame's time.
  std::uint64_t steps_seen{};
  double step_first{};
  double step_min{};
  double step_max{};
  double step_sum{};
  std::chrono::steady_clock::time_point started{};
};

// A deficit this large (one second of timeline) is no frame hitch; it is
// reported once per session, since catching it up fast-forwards the sequence.
constexpr std::int64_t kBacklogReport = 30;

[[nodiscard]] const char* site_name(GuestAddress site) noexcept {
  return site == kExecDD ? "DD" : site == kExecEM ? "EM" : "?";
}

void report_session_end(const Session& session) {
  if (!session.ticks_issued) return;
  const double seconds =
      std::chrono::duration<double>(session.last_exec - session.started).count();
  std::fprintf(stderr,
               "[Gracemeria] cutscene-resync %s: session ended after %llu tick(s) in %.2f s; %llu "
               "catch-up frame(s) ran %llu extra tick(s), largest deficit %lld; r3 0x%08llX "
               "changed %llu time(s); f1 step first %.6f min %.6f max %.6f sum %.4f over %llu "
               "frame(s)\n",
               site_name(session.site), static_cast<unsigned long long>(session.ticks_issued),
               seconds, static_cast<unsigned long long>(session.catch_up_frames),
               static_cast<unsigned long long>(session.extra_ticks),
               static_cast<long long>(session.largest_deficit),
               static_cast<unsigned long long>(session.first_r3),
               static_cast<unsigned long long>(session.r3_changes), session.step_first,
               session.step_min, session.step_max, session.step_sum,
               static_cast<unsigned long long>(session.steps_seen));
}

void record_step(Session& session, double step) {
  if (!session.steps_seen++) {
    session.step_first = session.step_min = session.step_max = step;
  } else {
    session.step_min = std::min(session.step_min, step);
    session.step_max = std::max(session.step_max, step);
  }
  session.step_sum += step;
  if (session.steps_seen <= 8u)
    std::fprintf(stderr, "[Gracemeria] cutscene-resync %s: frame %llu f1 step %.6f\n",
                 site_name(session.site), static_cast<unsigned long long>(session.steps_seen),
                 step);
}

// GRACEMERIA_CUTSCENE_RESYNC=0 measures and reports the deficit but runs no
// catch-up ticks: an A/B switch for telling the resync's effect on a sequence
// (timeline jumps at cuts, poses) apart from the title's own behaviour.
[[nodiscard]] bool catch_up_enabled() {
  static const bool enabled = [] {
    const char* value = std::getenv("GRACEMERIA_CUTSCENE_RESYNC");
    const bool on = !(value && std::strcmp(value, "0") == 0);
    if (!on)
      std::fprintf(stderr,
                   "[Gracemeria] cutscene-resync: catch-up disabled by GRACEMERIA_CUTSCENE_RESYNC=0; "
                   "deficits are measured only\n");
    return on;
  }();
  return enabled;
}

// Exec runs only on the guest game thread, so the session needs no lock.
Session g_session;
thread_local bool t_inside_exec = false;

// The guest-visible audio clock, read through the same export the title
// calls. False until audio has consumed its first samples.
[[nodiscard]] bool read_audio_clock(ExecutionContext& context, std::uint32_t& samples) {
  CpuState scratch = context.state;
  if (!context.runtime.external_call("xboxkrnl.exe", kRenderDriverTicOrdinal, scratch, context.memory))
    return false;
  samples = static_cast<std::uint32_t>(scratch.gpr[3]);
  return samples != 0u;
}

bool exec_with_resync(ExecutionContext& context, GuestAddress exec, const char* site) {
  // The hook fires again when Exec itself is called below: run the body.
  if (t_inside_exec) return false;

  const auto now = std::chrono::steady_clock::now();
  const auto r3 = context.state.gpr[3];
  if (g_session.site != exec || g_session.last_exec == std::chrono::steady_clock::time_point{} ||
      now - g_session.last_exec > kSessionReset) {
    report_session_end(g_session);
    g_session = Session{exec};
    g_session.first_r3 = r3;
    g_session.started = now;
    std::fprintf(stderr, "[Gracemeria] cutscene-resync %s: session started (r3 0x%08llX)\n",
                 site_name(exec), static_cast<unsigned long long>(r3));
  } else if (r3 != g_session.first_r3) {
    // Whether r3 (the sequencer's this) identifies one sequence decides if it
    // can end a session; recorded until that is known.
    ++g_session.r3_changes;
  }
  g_session.last_exec = now;
  const double step = context.state.fpr(1);
  record_step(g_session, step);
  const double step_samples = step * kSamplesPerSecond;

  std::uint32_t samples = 0;
  const bool clock_ok = read_audio_clock(context, samples);
  const bool anchoring = clock_ok && !g_session.clock_valid;
  if (anchoring) {
    // This frame's own tick is "now" on the audio timeline.
    g_session.clock_valid = true;
    g_session.baseline = samples;
    g_session.ticks_issued = 0;
    g_session.timeline_samples = 0.0;
  }

  // The catch-up ticks start from Exec's own inputs, not the registers the
  // first call left behind.
  const CpuState inputs = context.state;
  // Cleared however the calls end, including a thread termination unwinding
  // through them.
  struct InsideExec {
    InsideExec() noexcept { t_inside_exec = true; }
    ~InsideExec() { t_inside_exec = false; }
  } inside_exec;
  bool ok = gracemeria::ac6::call_guest_function(context, exec, site);
  ++g_session.ticks_issued;
  // The anchoring frame's step covers time before the anchor.
  if (!anchoring && step_samples > 0.0 && std::isfinite(step_samples))
    g_session.timeline_samples += step_samples;

  if (ok && clock_ok && g_session.clock_valid) {
    // Wrapping subtraction: the tic is a 32-bit counter.
    const auto audio_samples = static_cast<double>(samples - g_session.baseline);
    const auto deficit = steps_behind(audio_samples - g_session.timeline_samples, step_samples);
    g_session.largest_deficit = std::max(g_session.largest_deficit, deficit);
    if (deficit >= 2 && catch_up_enabled()) {
      const auto extras = catch_up_ticks(deficit);
      for (std::int64_t i = 0; i < extras && ok; ++i) {
        context.state = inputs;
        ok = gracemeria::ac6::call_guest_function(context, exec, site);
        ++g_session.ticks_issued;
        g_session.timeline_samples += step_samples;
      }
      ++g_session.catch_up_frames;
      g_session.extra_ticks += static_cast<std::uint64_t>(extras);
      if (g_session.catch_up_frames == 1u ||
          (deficit >= kBacklogReport && !g_session.reported_backlog)) {
        g_session.reported_backlog = g_session.reported_backlog || deficit >= kBacklogReport;
        std::fprintf(stderr,
                     "[Gracemeria] cutscene-resync %s: timeline %lld step(s) behind its audio after "
                     "%llu tick(s), ran %lld catch-up tick(s)\n",
                     site, static_cast<long long>(deficit),
                     static_cast<unsigned long long>(g_session.ticks_issued),
                     static_cast<long long>(extras));
      }
    }
  }
  return true;
}

}  // namespace

// CAce6DemoManager::Exec entry.
bool ac6CutsceneResyncHookDD(ExecutionContext& context) {
  return exec_with_resync(context, kExecDD, "cutscene-resync DD");
}

// CX360DemoManagerEM::Exec entry.
bool ac6CutsceneResyncHookEM(ExecutionContext& context) {
  return exec_with_resync(context, kExecEM, "cutscene-resync EM");
}
