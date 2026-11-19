// AC6 frame hand-off order, as Xenon instruction hooks.
//
// At the end of each main-loop frame the main thread runs the frame end
// (0x821D7EB4: bl 0x82331E78). Inside it, after the swap, 0x8233A610 releases
// the render worker (its request manager's state 1) to build the next lists.
// The main loop then advances the frame slot - the index of the game's
// three-frame rings, [r31+4] at 0x821D7ECC - and calls 0x82331DE8.
// The worker's 2D-layer callbacks read that slot assuming it has already
// moved (they bind the vertex buffer of slot - 1, where the vertices were
// written). On the console the main thread always wins the few instructions
// between the release and the advance; on a PC the released worker can run
// first, read the old slot and draw this frame's 2D layers from the previous
// frame's vertices (quads showing each other's textures).
//
// So the release made inside the main loop's frame end is held and made at
// 0x82331DE8's entry, right after the advance - the order the console's
// scheduling guaranteed. Releases anywhere else (boot, loading screens) are
// untouched. GRACEMERIA_FRAME_HANDOFF_ORDER=0 keeps the game's own order.
//
// The race and this ordering were described by GracemeriaRecomp
// (Dipshet/GracemeriaRecomp, GPL-3.0, src/game/frame_handoff.cpp); the sites
// were verified in this executable's disassembly and this implementation is
// Gracemeria's own. Enabled by analysis/hooks.json.

#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "xenon/cpu/runtime.hpp"

namespace gracemeria::ac6 {
bool call_guest_function(xenon::cpu::ExecutionContext& context, xenon::cpu::GuestAddress target,
                         const char* site);
}

namespace {

using xenon::cpu::ExecutionContext;
using xenon::cpu::GuestAddress;

constexpr GuestAddress kWorkerRelease = 0x8233A610u;

bool handoff_order_enabled() {
  static const bool enabled = [] {
    const char* value = std::getenv("GRACEMERIA_FRAME_HANDOFF_ORDER");
    return !value || value[0] != '0';
  }();
  return enabled;
}

// Per thread: only the main loop's own thread holds or makes the release.
thread_local bool t_in_loop_frame_end = false;
thread_local std::uint32_t t_held_release = 0;  // the request manager, 0: none

}  // namespace

// 0x821D7EB4 (the main loop's `bl 0x82331E78`): its frame end begins.
void ac6FrameHandoffLoopEndHook(ExecutionContext&) { t_in_loop_frame_end = true; }

// 0x821D7EB8 (the instruction after that call): the frame end is over.
void ac6FrameHandoffLoopEndDoneHook(ExecutionContext&) { t_in_loop_frame_end = false; }

// 0x8233A610 entry, action "return" on true: inside the main loop's frame end
// the worker's release is held instead of made.
bool ac6FrameHandoffReleaseHook(ExecutionContext& context) {
  if (!t_in_loop_frame_end || t_held_release != 0u || !handoff_order_enabled()) return false;
  t_held_release = static_cast<std::uint32_t>(context.state.gpr[3]);
  return t_held_release != 0u;
}

// 0x82331DE8 entry (called right after the slot advance; it takes no
// arguments): a held release is made now.
void ac6FrameHandoffAdvanceHook(ExecutionContext& context) {
  const auto manager = t_held_release;
  if (manager == 0u) return;
  t_held_release = 0u;
  context.state.gpr[3] = manager;
  if (!gracemeria::ac6::call_guest_function(context, kWorkerRelease, "frame hand-off release")) {
    static bool reported = false;
    if (!reported) {
      reported = true;
      std::fprintf(stderr, "[Gracemeria] frame hand-off: the held worker release did not return\n");
    }
  }
}
