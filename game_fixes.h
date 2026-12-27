// What the hosts call in the game's own fixes (game_fixes.cpp).
#pragma once

namespace fable3 {

// Clears what the hooks remember about a running game. Both hosts call it before the title starts,
// as one process may start it more than once.
void ResetGameFixes();

}  // namespace fable3
