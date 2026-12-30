// The player's copy of the game, in any form it comes in, as the folder the build and the game read.
#pragma once
#include "dse_common.hpp"

struct Answers {
    fs::path game;           // what the player picked
    fs::path rpcs3;          // rpcs3.exe or its folder
    bool get_rpcs3 = false;  // the player asked for RPCS3 to be downloaded
    bool msvc_license = false, sdk_license = false;  // accepted: the setup may download Microsoft's compiler
};

struct Source {
    enum Kind {
        kFolder,        // PARAM.SFO + USRDIR: the installed game
        kPackage,       // the Dead Space 2 disc's folder: PKGDIR\PKG00\INSTALL.PKG
        kImagePackage,  // an image of that disc
        kImageFolder,   // an image that holds the installed game's files
    } kind = kFolder;
    fs::path path;            // the folder, the package or the image
    std::string inner;        // in an image: the package, or the folder with PARAM.SFO ("" = the root)
    unsigned long long bytes = 0;  // the package's or the image's files
    bool has_program = false;      // EBOOT.elf (or an EBOOT.BIN that is already decrypted) is there
};

// What the picked file or folder is. Prints the reason and returns an exit code when it can't be used.
int identify(const Answers& a, Source& s);

// Free space the copy needs, without the build.
unsigned long long space_needed(const Source& s, const fs::path& copy);

bool program_ok(const fs::path& elf);          // the decrypted program this port is made for
bool copy_complete(const fs::path& game_dir);  // game_dir\PS3_GAME is whole (copied.txt)

// The folder of a usable RPCS3: the one picked, else the one an earlier setup downloaded, else a new download
// if the player asked for it. Asks for the input rpcs3 when there is none.
int find_rpcs3(const Answers& a, const fs::path& data, fs::path& dir);

// Makes game_dir\PS3_GAME from the source: copied, unpacked and with EBOOT.elf. `rpcs3` may be empty when
// nothing has to be decrypted.
int make_copy(const Source& s, const fs::path& game_dir, const fs::path& work, const fs::path& rpcs3);
