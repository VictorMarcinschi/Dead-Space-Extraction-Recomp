// Diagnostic hooks into game code (recomp config tools/recomp/hooks_<ID>.txt). They only log, and only
// when their environment variable is set. Every hook checks the code bytes it expects. None yet for
// Dead Space Extraction; Heavenly Sword's (RFOM_HS_NEAREST_LOG, the nearest-element search) is in git history
// (commit b2f910a) and docs/hs/CLAUDE_HS.md.
#include "modules.hpp"

namespace rfom::hle {

void register_game_debug_hooks() {}

}  // namespace rfom::hle
