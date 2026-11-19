// Behaviour of the US revision's host-timing hooks, run against a FlatMemory
// guest whose "compiled functions" are recorders standing in for AC6's code.

#include <array>
#include <bit>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "xenon/cpu/flat_memory.hpp"
#include "xenon/cpu/runtime.hpp"

using xenon::cpu::CompiledLookupKind;
using xenon::cpu::CpuState;
using xenon::cpu::ExecutionContext;
using xenon::cpu::ExecutionResult;
using xenon::cpu::FlowReason;
using xenon::cpu::GuestAddress;
using xenon::cpu::MemoryPort;
using xenon::cpu::NativeCompiledEntry;

// revisions/usa-retail-tu0/hooks/
void ac6EffectModeSubmitHook(ExecutionContext& context);
bool ac6EffectModeDispatchHook(ExecutionContext& context);
bool ac6CutsceneResyncHookDD(ExecutionContext& context);
bool ac6CutsceneResyncHookEM(ExecutionContext& context);
void ac6FrameRateHoldHook(ExecutionContext& context);
void ac6FlightInputHook(ExecutionContext& context);
void ac6PresentTimingHook(ExecutionContext& context);
void ac6FrameHandoffLoopEndHook(ExecutionContext& context);
void ac6FrameHandoffLoopEndDoneHook(ExecutionContext& context);
bool ac6FrameHandoffReleaseHook(ExecutionContext& context);
void ac6FrameHandoffAdvanceHook(ExecutionContext& context);

namespace {

constexpr GuestAddress kDrawX360 = 0x820B25D0u;
constexpr GuestAddress kDrawAce6 = 0x822B0AD8u;
constexpr GuestAddress kUpdate = 0x822B2E20u;
constexpr GuestAddress kModeOneStep = 0x822B0848u;
constexpr GuestAddress kDispatcher = 0x822B3248u;
constexpr GuestAddress kExecDD = 0x82184460u;
constexpr GuestAddress kExecEM = 0x821856F8u;
constexpr GuestAddress kCallerReturn = 0x82400010u;
constexpr GuestAddress kWorkerRelease = 0x8233A610u;

struct Call {
  GuestAddress target{};
  std::uint64_t r3{};
  std::uint64_t r4{};
  double f1{};
};
std::vector<Call> g_calls;
std::uint32_t g_audio_tic = 0;

// A guest function: records its inputs, clobbers volatile registers as real
// code does, and returns to LR.
template <GuestAddress Target>
ExecutionResult recorded_function(ExecutionContext& context) {
  g_calls.push_back({Target, context.state.gpr[3], context.state.gpr[4], context.state.fpr(1)});
  context.state.gpr[3] = 0xDEADBEEFu;
  context.state.gpr[4] = 0xDEADBEEFu;
  const auto lr = static_cast<GuestAddress>(context.state.lr & ~3ull);
  return {FlowReason::Return, lr, 0};
}

// Exec as generated code runs it: the entry hook fires first and, inside the
// hook's own call, must let the body run.
template <GuestAddress Target, bool (*Hook)(ExecutionContext&)>
ExecutionResult hooked_exec(ExecutionContext& context) {
  assert(!Hook(context));
  return recorded_function<Target>(context);
}

NativeCompiledEntry lookup(void*, ExecutionContext&, GuestAddress target, CompiledLookupKind) {
  switch (target) {
    case kDrawX360: return &recorded_function<kDrawX360>;
    case kDrawAce6: return &recorded_function<kDrawAce6>;
    case kUpdate: return &recorded_function<kUpdate>;
    case kModeOneStep: return &recorded_function<kModeOneStep>;
    case kExecDD: return &hooked_exec<kExecDD, ac6CutsceneResyncHookDD>;
    case kExecEM: return &hooked_exec<kExecEM, ac6CutsceneResyncHookEM>;
    case kWorkerRelease: return &hooked_exec<kWorkerRelease, ac6FrameHandoffReleaseHook>;
    default: return nullptr;
  }
}

// XAudioGetRenderDriverTic is the only export the hooks call.
class TestRuntime final : public xenon::cpu::RuntimeServices {
 public:
  ExecutionResult call(GuestAddress target, CpuState&, MemoryPort&) override {
    return {FlowReason::Branch, target, 0};
  }
  ExecutionResult syscall(std::uint32_t level, CpuState& state, MemoryPort&) override {
    return {FlowReason::Syscall, state.cia + 4u, level};
  }
  ExecutionResult trap(std::uint32_t code, CpuState& state, MemoryPort&) override {
    return {FlowReason::Trap, state.cia, code};
  }
  std::uint64_t read_spr(std::uint32_t, const CpuState&) override { return 0; }
  void write_spr(std::uint32_t, std::uint64_t, CpuState&) override {}
  std::uint64_t read_time_base(const CpuState& state) override { return state.time_base; }
  bool external_call(std::string_view module, std::uint32_t ordinal, CpuState& state, MemoryPort&) override {
    if (module != "xboxkrnl.exe" || ordinal != 0x34Cu) return false;
    state.gpr[3] = g_audio_tic;
    return true;
  }
  // The input contexts the hooks selected, in order.
  std::vector<std::string> input_contexts;
  const xenon::cpu::ModuleServicesV1* module_services() noexcept override { return &services_; }

 private:
  static std::int32_t set_input_context(void* self, const char* name) {
    static_cast<TestRuntime*>(self)->input_contexts.emplace_back(name ? name : "");
    return 0;
  }
  xenon::cpu::ModuleServicesV1 services_{xenon::cpu::ModuleServicesV1::kAbiVersion,
                                         sizeof(xenon::cpu::ModuleServicesV1), this,
                                         &TestRuntime::set_input_context};
};

struct Guest {
  explicit Guest(std::uint32_t size = 0x01000000u, GuestAddress base = 0x82000000u)
      : memory{size, base} {
    context.compiled_lookup = &lookup;
    state.lr = kCallerReturn;
  }
  xenon::cpu::FlatMemory memory;
  TestRuntime runtime;
  CpuState state{};
  ExecutionContext context{state, memory, runtime};
};

// An effect manager: its vtable's +4 slot is the dispatcher and its +0x100
// slot the class's draw.
constexpr GuestAddress kVtableX360 = 0x82010000u;
constexpr GuestAddress kVtableAce6 = 0x82011000u;
constexpr GuestAddress kVtableUnknownDraw = 0x82012000u;
constexpr GuestAddress kManager = 0x82800000u;
constexpr GuestAddress kModeWord = kManager + 0xA1E84u;

void make_manager(Guest& guest, GuestAddress manager, GuestAddress vtable, GuestAddress draw) {
  guest.memory.write32_be(vtable + 4u, kDispatcher);
  guest.memory.write32_be(vtable + 0x100u, draw);
  guest.memory.write32_be(manager, vtable);
}

void submit(Guest& guest, GuestAddress job, std::uint32_t arg, std::uint32_t mode) {
  guest.memory.write32_be(job + 0xA1E84u, mode);
  guest.state.gpr[5] = job;
  guest.state.gpr[6] = arg;
  ac6EffectModeSubmitHook(guest.context);
}

bool dispatch(Guest& guest, GuestAddress job, std::uint32_t arg) {
  guest.state.gpr[3] = job;
  guest.state.gpr[4] = arg;
  guest.state.lr = kCallerReturn;
  g_calls.clear();
  return ac6EffectModeDispatchHook(guest.context);
}

void test_effect_jobs_run_their_submitted_mode() {
  Guest guest;
  make_manager(guest, kManager, kVtableX360, kDrawX360);
  const auto dt = std::bit_cast<std::uint32_t>(0.5f);
  // The update is submitted, then the draw overwrites the shared word before
  // the update's worker reads it.
  submit(guest, kManager, dt, 0u);
  submit(guest, kManager, 0x1234u, 2u);
  assert(guest.memory.read32_be(kModeWord) == 2u);

  assert(dispatch(guest, kManager, dt));
  assert(g_calls.size() == 1 && g_calls[0].target == kUpdate);
  assert(g_calls[0].r3 == kManager && g_calls[0].f1 == 0.5);
  assert(guest.state.lr == kCallerReturn);

  assert(dispatch(guest, kManager, 0x1234u));
  assert(g_calls.size() == 1 && g_calls[0].target == kDrawX360);
  assert(g_calls[0].r3 == kManager && g_calls[0].r4 == 0x1234u);
  assert(guest.state.lr == kCallerReturn);

  // Each record is claimed once: a repeat dispatch has none and runs the
  // original dispatcher.
  assert(!dispatch(guest, kManager, 0x1234u) && g_calls.empty());
  std::cout << "  [PASS] effect jobs run the mode they were submitted with\n";
}

void test_effect_mode_one_and_no_dispatch() {
  Guest guest;
  make_manager(guest, kManager, kVtableX360, kDrawX360);
  const auto dt = std::bit_cast<std::uint32_t>(0.25f);
  submit(guest, kManager, dt, 1u);
  assert(dispatch(guest, kManager, dt));
  assert(g_calls.size() == 1 && g_calls[0].target == kModeOneStep && g_calls[0].f1 == 0.25);

  // Mode 3 and above: the dispatcher returns without dispatching.
  submit(guest, kManager, 7u, 3u);
  assert(dispatch(guest, kManager, 7u) && g_calls.empty());
  std::cout << "  [PASS] mode 1 runs its step and mode 3 dispatches nothing\n";
}

void test_effect_draw_follows_the_manager_class() {
  Guest guest;
  make_manager(guest, kManager, kVtableAce6, kDrawAce6);
  submit(guest, kManager, 9u, 2u);
  assert(dispatch(guest, kManager, 9u));
  assert(g_calls.size() == 1 && g_calls[0].target == kDrawAce6);

  // A draw slot neither class has is not guessed at.
  constexpr GuestAddress kOther = 0x82900000u;
  make_manager(guest, kOther, kVtableUnknownDraw, 0x82123450u);
  submit(guest, kOther, 9u, 2u);
  assert(!dispatch(guest, kOther, 9u) && g_calls.empty());
  std::cout << "  [PASS] mode 2 runs the manager class's own draw\n";
}

void test_non_effect_jobs_are_not_recorded() {
  Guest guest;
  // A job whose vtable +4 slot is some other function.
  constexpr GuestAddress kJob = 0x82700000u;
  guest.memory.write32_be(0x82013004u, 0x82222220u);
  guest.memory.write32_be(kJob, 0x82013000u);
  submit(guest, kJob, 5u, 0u);
  assert(!dispatch(guest, kJob, 5u) && g_calls.empty());
  // A job that cannot be read (outside this guest's memory) is not a
  // manager, and is not recorded.
  guest.state.gpr[5] = 0x00001000u;
  guest.state.gpr[6] = 0;
  ac6EffectModeSubmitHook(guest.context);
  assert(!dispatch(guest, 0x00001000u, 0u) && g_calls.empty());
  std::cout << "  [PASS] only effect-manager jobs are recorded\n";
}

// Regression: the manager may live in any guest heap. The submit filter only
// took jobs between 0x82000000 and 0xC0000000 (the reference runtime's
// layout), so on Xenon no effect job was ever recorded and every dispatch ran
// the racy original - the fix never took effect in any session.
void test_manager_in_any_heap_is_recorded() {
  Guest guest{0x03000000u, 0x80000000u};
  constexpr GuestAddress kHeapManager = 0x80100000u;  // below the old window
  make_manager(guest, kHeapManager, kVtableX360, kDrawX360);
  submit(guest, kHeapManager, 0x77u, 0u);
  submit(guest, kHeapManager, 0x78u, 2u);
  assert(dispatch(guest, kHeapManager, 0x77u));
  assert(g_calls.size() == 1 && g_calls[0].target == kUpdate);
  assert(dispatch(guest, kHeapManager, 0x78u));
  assert(g_calls.size() == 1 && g_calls[0].target == kDrawX360);
  std::cout << "  [PASS] a manager outside the image's address window is recorded\n";
}

// One frame: Exec's caller passes the frame's step in f1 (1/30 s at the
// 360's cadence).
std::size_t run_exec(Guest& guest, bool (*hook)(ExecutionContext&), std::uint64_t r3,
                     double step = 1.0 / 30.0) {
  guest.state.gpr[3] = r3;
  guest.state.set_fpr(1, step);
  guest.state.lr = kCallerReturn;
  g_calls.clear();
  assert(hook(guest.context));
  assert(guest.state.lr == kCallerReturn);
  for (const auto& call : g_calls)  // every tick from Exec's own inputs
    assert(call.r3 == r3 && (call.f1 == step || (std::isnan(step) && std::isnan(call.f1))));
  return g_calls.size();
}

void test_cutscene_timeline_catches_up_with_its_audio() {
  Guest guest;
  // No audio consumed yet: no master clock, one tick.
  g_audio_tic = 0;
  assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x1111u) == 1u);
  // The first clock reading anchors the timeline: one tick.
  g_audio_tic = 48000u;
  assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x1111u) == 1u);
  // One tick of audio per frame stays in step.
  g_audio_tic += 1600u;
  assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x1111u) == 1u);
  // One tick of jitter is never corrected.
  g_audio_tic += 3200u;
  assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x1111u) == 1u);
  // A hitch: audio is now 6 ticks ahead of the 4 issued, 2 behind after this
  // frame's tick -> 2 catch-up ticks.
  g_audio_tic += 1600u * 3u;
  assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x2222u) == 3u);
  // A long stall catches up at most 4 extra ticks per frame, and the rest on
  // the following frames.
  g_audio_tic += 1600u * 20u;
  assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x3333u) == 5u);
  assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x3333u) == 5u);
  std::cout << "  [PASS] the cutscene timeline catches up with its audio, bounded per frame\n";
}

// Regression: the sequencer flips its double-buffered render state on every
// tick, so a frame must run an odd number of ticks. Three catch-up ticks (four
// in all) showed the renderer the other buffer - AC6 cutscenes flickered to
// the previous shot at every cut. A deficit of 3 now catches up 2, and the
// remaining tick follows with the next frame's pair.
void test_cutscene_frames_run_an_odd_number_of_ticks() {
  Guest guest;
  g_audio_tic = 48000u;
  // The other sequencer runs first, so the EM session below starts fresh.
  assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x5555u) == 1u);
  assert(run_exec(guest, ac6CutsceneResyncHookEM, 0x5555u) == 1u);
  // Audio four steps past the anchor, one step issued since: 3 behind, of
  // which 2 are caught up.
  g_audio_tic += 1600u * 4u;
  assert(run_exec(guest, ac6CutsceneResyncHookEM, 0x5555u) == 3u);
  // Audio two more steps on: 2 behind (1 left over + 1 new).
  g_audio_tic += 1600u * 2u;
  assert(run_exec(guest, ac6CutsceneResyncHookEM, 0x5555u) == 3u);
  // A large deficit takes the largest even catch-up, never an odd one.
  g_audio_tic += 1600u * 9u;
  const auto ticks = run_exec(guest, ac6CutsceneResyncHookEM, 0x5555u);
  assert(ticks == 5u && ticks % 2u == 1u);
  std::cout << "  [PASS] every frame of a cutscene runs an odd number of ticks\n";
}

// Regression (AC6 briefing and hangar played fast; the opening cutscene ran
// 582 extra steps, ~19 s ahead of its soundtrack): Exec advances its timeline
// by the frame's measured time in f1, so a slow frame's step already covers
// the audio that passed. The deficit was counted in 1/30 s ticks, which lag
// the audio at any rate under 30 fps, and each catch-up call then added a
// second slow frame's worth of time.
void test_slow_frames_whose_steps_keep_pace_run_no_catch_up() {
  Guest guest;
  g_audio_tic = 48000u;
  // A fresh DD session (the previous test left EM running), anchored here.
  assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x6666u, 0.075) == 1u);
  // The briefing's ~13 fps: each frame 0.075 s of audio and a 0.075 s step,
  // with the caller's timer jitter around it, for 40 frames (3 s; the old
  // count saw 2.25 ticks of deficit per frame).
  constexpr std::array<double, 4> kJitter{0.0, 0.004, -0.003, -0.001};
  for (std::uint32_t frame = 0; frame < 40u; ++frame) {
    const double step = 0.075 + kJitter[frame % kJitter.size()];
    g_audio_tic += static_cast<std::uint32_t>(step * 48000.0);
    assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x6666u, step) == 1u);
  }
  // A hitch the step does not pass on whole: 0.3 s of audio, a 0.075 s step,
  // leaves the timeline 3 steps behind -> 2 catch-up calls of that step.
  g_audio_tic += 14400u;
  assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x6666u, 0.075) == 3u);
  // The one step still owed is jitter-sized: no more catch-up.
  g_audio_tic += 3600u;
  assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x6666u, 0.075) == 1u);
  // A step that measures nothing (zero, NaN) catches nothing up.
  g_audio_tic += 48000u;
  assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x6666u, 0.0) == 1u);
  assert(run_exec(guest, ac6CutsceneResyncHookDD, 0x6666u, std::nan("")) == 1u);
  std::cout << "  [PASS] slow frames whose steps keep pace with the audio run no catch-up\n";
}

void test_cutscene_sequencer_change_starts_a_new_session() {
  Guest guest;
  g_audio_tic = 96000u;
  assert(run_exec(guest, ac6CutsceneResyncHookEM, 0x4444u) == 1u);
  // The EM sequencer's own anchor: audio that ran before it does not count.
  g_audio_tic += 1600u;
  assert(run_exec(guest, ac6CutsceneResyncHookEM, 0x4444u) == 1u);
  for (const auto& call : g_calls) assert(call.target == kExecEM);
  std::cout << "  [PASS] each sequencer is anchored to the audio clock when it starts\n";
}

// The game's frame-rate struct (0x827BE1F0): fps, vblank rate, 0, vblanks per frame.
constexpr GuestAddress kFrameRate = 0x827BE1F0u;

void set_frame_rate(Guest& guest, std::uint32_t fps, std::uint32_t interval) {
  guest.memory.write32_be(kFrameRate, fps);
  guest.memory.write32_be(kFrameRate + 4u, 60u);
  guest.memory.write32_be(kFrameRate + 8u, 0u);
  guest.memory.write32_be(kFrameRate + 12u, interval);
}

void test_front_end_is_held_at_thirty() {
  Guest guest;
  // The briefing and hangar ask for 60: held at 30, fps included, so the
  // animation player's per-frame step matches the cadence.
  set_frame_rate(guest, 60u, 1u);
  ac6FrameRateHoldHook(guest.context);
  assert(guest.memory.read32_be(kFrameRate + 12u) == 2u);
  assert(guest.memory.read32_be(kFrameRate) == 30u);
  // Missions and cutscenes (30) and anything slower are the game's own.
  set_frame_rate(guest, 30u, 2u);
  ac6FrameRateHoldHook(guest.context);
  assert(guest.memory.read32_be(kFrameRate + 12u) == 2u && guest.memory.read32_be(kFrameRate) == 30u);
  set_frame_rate(guest, 20u, 3u);
  ac6FrameRateHoldHook(guest.context);
  assert(guest.memory.read32_be(kFrameRate + 12u) == 3u && guest.memory.read32_be(kFrameRate) == 20u);
  std::cout << "  [PASS] a 60 fps front end is held at 30, slower rates are untouched\n";
}

void test_flight_selects_the_flight_controls() {
  Guest guest;
  ac6PresentTimingHook(guest.context);  // nothing to leave yet
  assert(guest.runtime.input_contexts.empty());
  ac6FlightInputHook(guest.context);
  ac6FlightInputHook(guest.context);
  ac6PresentTimingHook(guest.context);  // still flying
  assert((guest.runtime.input_contexts == std::vector<std::string>{"flight"}));
  // The flight update stopped (pause, cutscene, results): back to the menus.
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  ac6PresentTimingHook(guest.context);
  ac6PresentTimingHook(guest.context);
  assert((guest.runtime.input_contexts == std::vector<std::string>{"flight", "menu"}));
  ac6FlightInputHook(guest.context);
  assert(guest.runtime.input_contexts.back() == "flight");
  std::cout << "  [PASS] the flight controls follow the player's flight update\n";
}

// The main loop's frame end releases the render worker; the release is held
// until the frame slot has advanced (0x82331DE8), then made with the same
// request manager. Releases outside the loop's frame end run at once.
void test_worker_release_waits_for_the_slot_advance() {
  Guest guest;
  g_calls.clear();
  constexpr std::uint64_t kManager = 0x82700000u;

  // Outside the main loop's frame end (boot, loading): not held.
  guest.state.gpr[3] = kManager;
  assert(!ac6FrameHandoffReleaseHook(guest.context));

  // The loop's frame end: held, and a second release in it runs at once.
  ac6FrameHandoffLoopEndHook(guest.context);
  guest.state.gpr[3] = kManager;
  assert(ac6FrameHandoffReleaseHook(guest.context));
  guest.state.gpr[3] = kManager + 0x100u;
  assert(!ac6FrameHandoffReleaseHook(guest.context));
  ac6FrameHandoffLoopEndDoneHook(guest.context);
  assert(g_calls.empty());

  // After the slot advance: the held release is made, once.
  guest.state.lr = kCallerReturn;
  guest.state.gpr[3] = 0u;
  ac6FrameHandoffAdvanceHook(guest.context);
  assert(g_calls.size() == 1u);
  assert(g_calls[0].target == kWorkerRelease && g_calls[0].r3 == kManager);
  assert(guest.state.lr == kCallerReturn);
  ac6FrameHandoffAdvanceHook(guest.context);
  assert(g_calls.size() == 1u);

  // A frame end that releases nothing leaves nothing to make.
  ac6FrameHandoffLoopEndHook(guest.context);
  ac6FrameHandoffLoopEndDoneHook(guest.context);
  ac6FrameHandoffAdvanceHook(guest.context);
  assert(g_calls.size() == 1u);
  std::cout << "  [PASS] the render worker is released after the frame slot advances\n";
}

}  // namespace

int main() {
  std::cout << "Gracemeria US host-timing hooks:\n";
  test_effect_jobs_run_their_submitted_mode();
  test_effect_mode_one_and_no_dispatch();
  test_effect_draw_follows_the_manager_class();
  test_non_effect_jobs_are_not_recorded();
  test_manager_in_any_heap_is_recorded();
  test_cutscene_timeline_catches_up_with_its_audio();
  test_cutscene_sequencer_change_starts_a_new_session();
  test_slow_frames_whose_steps_keep_pace_run_no_catch_up();
  test_cutscene_frames_run_an_odd_number_of_ticks();
  test_front_end_is_held_at_thirty();
  test_flight_selects_the_flight_controls();
  test_worker_release_waits_for_the_slot_advance();
  return 0;
}
