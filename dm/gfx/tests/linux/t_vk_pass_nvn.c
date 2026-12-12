// t_vk_pass's record layer: hle_nvn.c, which the replay (dm/gfx/vkr, whose device the pass-through layer shares) calls into, compiled as the host compiles it beside the
// pass-through layer (t_vk_nvn.c #includes it the same way). Nothing here is called by t_vk_pass.c but dm_gfx_enter / dm_gfx_leave, the gate around graphics work.
#include "game_profile.h"
#include "../../nvn/hle_nvn.c"
