// Fable III, default.xex 0.0.0.3 (title 4D5308D6, media D99E18E7): game-specific host code.
//
// Every address belongs to that executable.

#include "fable3_pch.h"

#include <sched.h>
#include <time.h>

#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <unordered_set>

#include <rex/logging/log_category.h>

#include "game_fixes.h"

namespace {

using Clock = std::chrono::steady_clock;

void SleepMicroseconds(long microseconds) {
  const timespec pause = {0, microseconds * 1000};
  nanosleep(&pause, nullptr);
}

}  // namespace

// The XDK Direct3D library waits for the GPU (ring buffer space, fences) in loops that call
// sub_82D25890 with a wait record its callers keep on their stack. It pauses with 32 db16cyc
// instructions, checks for a GPU hang, and returns 1 to keep waiting. The pause translates to
// nothing, so a waiting thread would spin a whole core. A check that says "keep waiting" yields
// during the first millisecond of a wait, so short waits end as soon as the GPU catches up, and
// sleeps 0.1 ms at a time after that. Checks more than 1 ms apart belong to different waits.
REX_EXTERN(__imp__sub_82D25890);
REX_HOOK_RAW(sub_82D25890) {
  thread_local u32 wait_record = 0;
  thread_local Clock::time_point wait_started;
  thread_local Clock::time_point last_check;
  const u32 record = ctx.r3.u32;
  __imp__sub_82D25890(ctx, base);
  if (ctx.r3.u32 == 0) {
    wait_record = 0;
    return;
  }
  const auto now = Clock::now();
  if (record != wait_record || now - last_check > std::chrono::milliseconds(1)) {
    wait_record = record;
    wait_started = now;
  }
  if (now - wait_started < std::chrono::milliseconds(1)) {
    sched_yield();
  } else {
    SleepMicroseconds(100);
  }
  last_check = Clock::now();
}

// The lock on the renderer. The drawing thread (sub_822E1CE0) holds it for the whole of each picture, the
// wait for the next tick included, lets it go and takes it again at once. The game thread needs it to begin or
// end a loading screen (sub_822E25F0). A lock let go while others wait stays free until one of them has
// woken, and here the drawing thread was always quicker: the game thread waited up to a minute and a half
// behind a black picture. On the console the lock goes to the thread that waits. So a thread about to take a lock
// that was let go for somebody else first gives that thread up to 20 ms to take it.
namespace {
std::atomic<u8*> g_guest_memory{nullptr};

void LetWaiterGoFirst(u8* base, u32 section) {
  // RTL_CRITICAL_SECTION: the count of owners and waiters, less one, at +16 and the owner at +24.
  const auto given_up = Clock::now() + std::chrono::milliseconds(20);
  while (static_cast<i32>(REX_LOAD_U32(section + 16)) >= 0 && REX_LOAD_U32(section + 24) == 0 &&
         Clock::now() < given_up) {
    SleepMicroseconds(20);
  }
}
}  // namespace

// The game's scoped lock: (lock object, section, whether to only try).
REX_EXTERN(__imp__sub_8221DBC0);
REX_HOOK_RAW(sub_8221DBC0) {
  g_guest_memory.store(base, std::memory_order_relaxed);
  if ((ctx.r5.u32 & 0xFF) == 0) {
    LetWaiterGoFirst(base, ctx.r4.u32);
  }
  __imp__sub_8221DBC0(ctx, base);
}

// The drawing thread's own two calls (midasm_hook in the manifest). It has used the scoped lock before.
void Fable3TakeRendererLock(PPCRegister& section) {
  if (u8* base = g_guest_memory.load(std::memory_order_relaxed)) {
    LetWaiterGoFirst(base, section.u32);
  }
}

// SwitchToThread (sub_830FF0C8). The game's two main loops (sub_82312B80, sub_821CB758) count ticks of 1/30 s
// and call it over and over until the next tick is due, as do a few waits for other threads. On the
// console the call gives the core to a thread of lower priority; here it returns at once. Calls that follow each other closely are one wait: it yields for
// the first millisecond and sleeps 0.2 ms at a time after that.
namespace fable3 {
void (*g_between_frames)(PPCContext& ctx, u8* base) = nullptr;
}
REX_EXTERN(__imp__sub_830FF0C8);
REX_HOOK_RAW(sub_830FF0C8) {
  thread_local Clock::time_point wait_started;
  thread_local Clock::time_point last_call;
  __imp__sub_830FF0C8(ctx, base);
  const auto now = Clock::now();
  if (now - last_call > std::chrono::milliseconds(1)) {
    wait_started = now;
  } else if (now - wait_started > std::chrono::milliseconds(1)) {
    SleepMicroseconds(200);
  }
  last_call = Clock::now();
}

// XInputGetState (sub_82274668) and XInputGetCapabilities (sub_82264A60). Every question asks the app's UI thread
// for news of the controllers and waits for it, and the game asks about all four players every frame.
// A player without a controller is asked about again only twice a second.
namespace {
constexpr u32 kNotConnected = 1167;
std::array<std::atomic<i64>, 4> g_ask_again{};

i64 NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

void AskController(PPCContext& ctx, u8* base, PPCFunc* ask) {
  const u32 user = ctx.r3.u32;
  if (user == 0 && fable3::g_between_frames != nullptr) {
    fable3::g_between_frames(ctx, base);
  }
  if (user < 4 && NowMs() < g_ask_again[user].load(std::memory_order_relaxed)) {
    ctx.r3.u64 = kNotConnected;
    return;
  }
  ask(ctx, base);
  if (user < 4 && ctx.r3.u32 == kNotConnected) {
    g_ask_again[user].store(NowMs() + 500, std::memory_order_relaxed);
  }
}
}  // namespace

REX_EXTERN(__imp__sub_82274668);
REX_HOOK_RAW(sub_82274668) { AskController(ctx, base, __imp__sub_82274668); }
REX_EXTERN(__imp__sub_82264A60);
REX_HOOK_RAW(sub_82264A60) { AskController(ctx, base, __imp__sub_82264A60); }

// Events the XAudio2 library writes itself.
//
// The library builds its events in its own memory, and the Xbox kernel uses that memory as the
// event. ReXGlue creates a host event the first time a guest address is waited on or signalled and
// keeps it, so it misses two things:
//
// - sub_82E78BA0 writes a new event in place. One at the address of a freed event inherits the old
//   host state.
// - The render client's shutdown (sub_82E78E30) sets its "stop" event (at client + 48), unregisters
//   the client and then resets the event with a plain store.
//
// The library here is the one of Green Lantern: Rise of the Manhunters, function for function. There the
// next film's client, built at the address of the last one, found "stop" still signalled on the host
// and never rendered, so the film stood still. After each of those writes the host event gets the
// state the guest header holds.
REX_EXTERN(__imp__KeSetEvent);
REX_EXTERN(__imp__KeResetEvent);

namespace {

void SyncGuestEvent(PPCContext& ctx, u8* base, u32 event) {
  if (event == 0) {
    return;
  }
  const PPCContext saved = ctx;
  ctx.r3.u64 = event;
  if (REX_LOAD_U32(event + 4) != 0) {
    ctx.r4.u64 = 0;  // priority increment
    ctx.r5.u64 = 0;  // no wait follows
    __imp__KeSetEvent(ctx, base);
  } else {
    __imp__KeResetEvent(ctx, base);
  }
  ctx = saved;
}

}  // namespace

REX_EXTERN(__imp__sub_82E78BA0);
REX_HOOK_RAW(sub_82E78BA0) {
  __imp__sub_82E78BA0(ctx, base);
  SyncGuestEvent(ctx, base, ctx.r3.u32);
}

REX_EXTERN(__imp__sub_82E78E30);
REX_HOOK_RAW(sub_82E78E30) {
  const u32 client = ctx.r3.u32;
  __imp__sub_82E78E30(ctx, base);
  SyncGuestEvent(ctx, base, REX_LOAD_U32(client + 48));
}

// Thread names. The game names its threads through the SetThreadName exception (RaiseException,
// sub_83101AE8), some of them from outside. In the runtime a new thread stores its own first name
// before it enters guest code; when both happen at the same moment, the same string is freed twice
// and the app aborts. Names only serve debuggers, so one that arrives before the thread has reached
// its XAPI entry (sub_8310A350) is dropped.
namespace {
std::mutex g_thread_lock;
std::unordered_set<u32> g_started_threads;
}  // namespace

REX_EXTERN(__imp__sub_8310A350);
REX_HOOK_RAW(sub_8310A350) {
  const u32 thread = REX_LOAD_U32(ctx.r13.u32 + 256);
  {
    std::lock_guard guard(g_thread_lock);
    g_started_threads.insert(REX_LOAD_U32(thread + 332));
  }
  __imp__sub_8310A350(ctx, base);
}

REX_EXTERN(__imp__sub_83101AE8);
REX_HOOK_RAW(sub_83101AE8) {
  constexpr u32 kSetThreadName = 0x406D1388;
  if (ctx.r3.u32 == kSetThreadName && ctx.r6.u32 != 0 && REX_LOAD_U32(ctx.r6.u32) == 0x1000) {
    const u32 target = REX_LOAD_U32(ctx.r6.u32 + 8);
    if (target != ~u32{0}) {
      std::lock_guard guard(g_thread_lock);
      if (!g_started_threads.contains(target)) {
        return;
      }
    }
  }
  __imp__sub_83101AE8(ctx, base);
}

// XContentCreate (sub_830FFDB0: user, drive name, content, flags, ...; the overlapped is the first
// argument on the stack). With an overlapped the runtime opens the package after this has returned
// and reads the drive name only then, but the name may be in the caller's stack frame. So the call
// comes back when the package is open.
REX_EXTERN(__imp__sub_830FFDB0);
REX_HOOK_RAW(sub_830FFDB0) {
  constexpr u32 kPending = 997;
  const u32 overlapped = REX_LOAD_U32(ctx.r1.u32 + 84);
  __imp__sub_830FFDB0(ctx, base);
  if (ctx.r3.u32 != kPending || overlapped == 0) {
    return;
  }
  const auto start = Clock::now();
  while (REX_LOAD_U32(overlapped) == kPending) {
    if (Clock::now() - start > std::chrono::seconds(60)) {
      REXLOG_WARN("XContentCreate did not finish in 60 s");
      break;
    }
    SleepMicroseconds(1000);
  }
}

// XUserReadProfileSettings(title, user, count, IDs, &bytes, buffer, overlapped). The game's own blobs
// (63E83FFD to 63E83FFF) are saved with 1,024 bytes, but the size asked for here counts the 1,000 a
// setting may hold. The runtime returns all 1,024, so reading them back on the next launch would write
// past the buffer. Ask for a buffer that holds them.
REX_EXTERN(__imp__sub_82EB1418);
REX_HOOK_RAW(sub_82EB1418) {
  const u32 bytes = ctx.r7.u32;
  __imp__sub_82EB1418(ctx, base);
  constexpr u32 kInsufficientBuffer = 122;
  if (ctx.r3.u32 == kInsufficientBuffer && bytes) REX_STORE_U32(bytes, REX_LOAD_U32(bytes) + 256);
}

namespace fable3 {
void ResetGameFixes() {
  std::lock_guard guard(g_thread_lock);
  g_started_threads.clear();
}
}  // namespace fable3
