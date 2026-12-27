// Test commands for the macOS build only; the iOS app does not contain them.
//
// The retail executable still has its script machine (Havok Script, Lua 5.1 as a language) with the
// compiler, and its "Debug" table. A line "lua <code>" or "luafile <path>" in the input script
// (input_script.cpp) runs a chunk through the function the game loads its own console scripts with,
// when the main loop reads the controllers, and prints what the chunk returns.
// "Debug.LoadLevel(...)" opens a region, so that more of the game can be loaded and its shaders recorded.
//
// Addresses belong to default.xex 0.0.0.3 (title 4D5308D6, media D99E18E7).

#include "fable3_pch.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>

#include <rex/logging/log_category.h>

namespace fable3 {
extern void (*g_between_frames)(PPCContext& ctx, uint8_t* base);
}

namespace {

std::mutex g_mutex;
std::deque<std::string> g_code;
std::atomic<int> g_waiting{0};
thread_local bool t_running = false;

REX_EXTERN(sub_8221F788);  // string(this, text, length or -1)
REX_EXTERN(sub_8221F208);  // ~string(this)
REX_EXTERN(sub_822E55C8);  // run a chunk (L, text, size, name as a string object)

// The chain sub_8233C3F0 follows from the game object to the script manager.
uint32_t ScriptManager(uint8_t* base) {
  uint32_t at = 0x83556540;
  for (const uint32_t offset : {0u, 12u, 4u, 176u, 4u, 0u}) {
    at = REX_LOAD_U32(at + offset);
    if (at < 0x10000 || at >= 0xF0000000) return 0;
  }
  return at;
}

void BetweenFrames(PPCContext& ctx, uint8_t* base) {
  if (g_waiting.load(std::memory_order_relaxed) == 0 || t_running) return;
  const uint32_t manager = ScriptManager(base);
  if (manager == 0) {
    static uint32_t misses = 0;
    if (misses++ % 200 == 0) REXLOG_INFO("no script machine yet");
    return;
  }
  std::string code;
  {
    std::lock_guard lock(g_mutex);
    if (g_code.empty()) return;
    code = g_code.front();
    g_code.pop_front();
    --g_waiting;
  }
  // The console function drops results but leaves an error's message in the machine's first free slot.
  code = "local function f() " + code + "\nend error(tostring(f()),0)";
  t_running = true;
  const PPCContext saved = ctx;
  // The text goes below the stack pointer, which is far from the end of the game thread's stack.
  const uint32_t room = (static_cast<uint32_t>(code.size()) + 256 + 15) & ~15u;
  ctx.r1.u64 = (ctx.r1.u32 - room - 512) & ~15u;
  const uint32_t string = ctx.r1.u32 + 256;
  const uint32_t top = REX_LOAD_U32(manager + 28);
  const uint32_t text = string + 16;
  std::memcpy(base + string + 4, "=test", 6);
  std::memcpy(base + text, code.c_str(), code.size() + 1);
  ctx.r3.u64 = string;
  ctx.r4.u64 = string + 4;
  ctx.r5.s64 = -1;
  sub_8221F788(ctx, base);
  ctx.r3.u64 = manager;
  ctx.r4.u64 = text;
  ctx.r5.u64 = code.size();
  ctx.r6.u64 = string;
  sub_822E55C8(ctx, base);
  const uint32_t value = REX_LOAD_U32(top);
  REXLOG_INFO("lua {:08X}: {}", manager, REX_LOAD_U32(top + 4) == 4 && value ?
              reinterpret_cast<const char*>(base + value + 8) : "(no text)");
  ctx.r3.u64 = string;
  sub_8221F208(ctx, base);
  ctx = saved;
  t_running = false;
}

}  // namespace

void RequestLua(const std::string& name, std::string rest) {
  fable3::g_between_frames = BetweenFrames;
  if (name == "luafile") {
    std::ifstream in(rest);
    std::stringstream text;
    text << in.rdbuf();
    rest = text.str();
  }
  std::lock_guard lock(g_mutex);
  g_code.push_back(rest);
  ++g_waiting;
}
