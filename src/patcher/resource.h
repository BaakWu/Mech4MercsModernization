#pragma once

#define IDR_HOOK_DLL 101
#define IDR_HOOK_INI 102
#define IDR_CORE_MANIFEST 103
#define IDR_OPTIONS_TEMPLATE 104
#define IDR_DDRAW_DLL 105
// Upscaled movies (issue #52): a "<id> <name> <sha256>" list, and each movie
// as RCDATA from IDR_HD_MOVIE_BASE.
#define IDR_HD_LIST 106
#define IDR_HD_MOVIE_BASE 1000
// Co-op campaign screens (issue #16): Content\MercsShellScripts\<name>, RCDATA
// from IDR_COOP_SCRIPT_BASE in the order of kCoopScripts (main.cpp).
#define IDR_COOP_SCRIPT_BASE 1900
