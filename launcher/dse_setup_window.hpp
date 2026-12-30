// The setup with a window, for players who start the program without RecompLauncher.
#pragma once
#include "dse_source.hpp"

// Asks for the game (and for RPCS3, when the setup needs it), runs `self --prepare` and shows its
// progress. Answers given already are not asked again. True: built, and the player pressed Play.
bool setup_window(const fs::path& self, const fs::path& data, Answers answers);
