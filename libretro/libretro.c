/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus-Next - libretro.c                                         *
 *   Copyright (C) 2020 M4xw <m4x@m4xw.net>                                *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.          *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <compat/strl.h>

#include "libretro.h"
#include "libretro_private.h"
#include "libretro_core_options.h"

#include "GLideN64_libretro.h"
#include "mupen64plus-next_common.h"

#include <libco.h>

#ifdef HAVE_LIBNX
#include <switch.h>
#endif
#include <pthread.h>
#include <glsm/glsmsym.h>

#include "api/m64p_frontend.h"
#include "api/m64p_types.h"
#include "device/r4300/r4300_core.h"
#include "device/memory/memory.h"
#include "main/main.h"
#include "api/callbacks.h"
#include "main/cheat.h"
#include "main/version.h"
#include "main/util.h"
#include "main/savestates.h"
#include "main/mupen64plus.ini.h"
#include "api/m64p_config.h"
#include "osal_files.h"
#include "main/rom.h"
#include "main/netplay.h"
#include "plugin/plugin.h"
#include "device/rcp/pi/pi_controller.h"
#include "device/rdram/rdram.h"
#include "device/rcp/rdp/rdp_core.h"
#include "device/pif/pif.h"
#include <time.h>
#include "libretro_memory.h"

#include "audio_plugin.h"

#ifndef PRESCALE_WIDTH
#define PRESCALE_WIDTH  640
#endif

#ifndef PRESCALE_HEIGHT
#define PRESCALE_HEIGHT 625
#endif

#define PATH_SIZE 2048

#define ISHEXDEC ((codeLine[cursor]>='0') && (codeLine[cursor]<='9')) || ((codeLine[cursor]>='a') && (codeLine[cursor]<='f')) || ((codeLine[cursor]>='A') && (codeLine[cursor]<='F'))

/* Forward declarations */
void inputGetKeys_default_descriptor(void);
#ifdef HAVE_THR_AL
void angrylion_set_filtering(unsigned filter_type);
void angrylion_set_vi_blur(unsigned value);
void angrylion_set_threads(unsigned value);
void angrylion_set_overscan(unsigned value);
void angrylion_set_synclevel(unsigned value);
void angrylion_set_vi_dedither(unsigned value);
void angrylion_set_vi(unsigned value);

struct rgba
{
    uint8_t b;
    uint8_t g;
    uint8_t r;
    uint8_t a;
};
extern struct rgba prescale[PRESCALE_WIDTH * PRESCALE_HEIGHT];
#endif // HAVE_THR_AL

#if defined(HAVE_PARALLEL_RDP)
#include "../mupen64plus-video-paraLLEl/parallel.h"

static struct retro_hw_render_callback hw_render;
static struct retro_hw_render_context_negotiation_interface_vulkan hw_context_negotiation;

// Joey64: the frontend's audio buffer status goes to parallel-RDP's automatic frame skip (N64_FRAMESKIP=2).
static void joey_audio_buffer_status(bool active, unsigned occupancy, bool underrun_likely)
{
    parallel_audio_buffer_status(active, occupancy, underrun_likely);
}
#endif

struct retro_perf_callback perf_cb;
retro_get_cpu_features_t perf_get_cpu_features_cb = NULL;

retro_log_printf_t log_cb = NULL;
retro_video_refresh_t video_cb = NULL;
retro_input_poll_t poll_cb = NULL;
retro_input_state_t input_cb = NULL;
retro_audio_sample_batch_t audio_batch_cb = NULL;
retro_environment_t environ_cb = NULL;
retro_environment_t environ_clear_thread_waits_cb = NULL;

struct retro_rumble_interface rumble;

save_memory_data saved_memory;

static cothread_t game_thread;
cothread_t retro_thread;

int astick_deadzone;
int astick_sensitivity;
int r_cbutton;
int l_cbutton;
int d_cbutton;
int u_cbutton;
bool alternate_mapping;

static uint8_t* game_data = NULL;
static uint32_t game_size = 0;

static bool     emu_initialized     = false;
static unsigned audio_buffer_size   = 2048;

static unsigned retro_filtering      = 0;
static bool     first_context_reset  = false;
static bool     initializing         = true;
static bool     load_game_successful = false;

static bool     context_setup_first_init = false;

bool libretro_swap_buffer;

uint32_t *blitter_buf = NULL;
uint32_t *blitter_buf_lock = NULL;
uint32_t retro_screen_width = 640;
uint32_t retro_screen_height = 480;
uint32_t screen_pitch = 0;

float retro_screen_aspect = 4.0 / 3.0;

static char rdp_plugin_last[32] = {0};

// Savestate globals
bool retro_savestate_complete = false;
int  retro_savestate_result = 0;

// 64DD globals
char* retro_dd_path_img = NULL;
char* retro_dd_path_rom = NULL;

// Other Subsystems
char* retro_transferpak_rom_path = NULL;
char* retro_transferpak_ram_path = NULL;

uint32_t CoreOptionCategoriesSupported = 0;
uint32_t CoreOptionUpdateDisplayCbSupported = 0;
uint32_t bilinearMode = 0;
uint32_t EnableHybridFilter = 0;
uint32_t EnableDitheringPattern = 0;
uint32_t RDRAMImageDitheringMode = 0;
uint32_t EnableDitheringQuantization = 0;
uint32_t EnableHWLighting = 0;
uint32_t CorrectTexrectCoords = 0;
uint32_t EnableTexCoordBounds = 0;
uint32_t EnableInaccurateTextureCoordinates = 0;
uint32_t enableNativeResTexrects = 0;
uint32_t enableLegacyBlending = 0;
uint32_t EnableCopyColorToRDRAM = 0;
uint32_t EnableCopyColorFromRDRAM = 0;
uint32_t EnableCopyDepthToRDRAM = 0;
uint32_t AspectRatio = 0;
uint32_t MaxTxCacheSize = 0;
uint32_t MaxHiResTxVramLimit = 0;
uint32_t txFilterMode = 0;
uint32_t txEnhancementMode = 0;
uint32_t txHiresEnable = 0;
uint32_t txHiresFullAlphaChannel = 0;
uint32_t txFilterIgnoreBG = 0;
uint32_t EnableFXAA = 0;
uint32_t MultiSampling = 0;
uint32_t EnableFragmentDepthWrite = 0;
uint32_t EnableShadersStorage = 0;
uint32_t EnableTextureCache = 0;
uint32_t EnableFBEmulation = 0;
uint32_t EnableFrameDuping = 0;
uint32_t EnableLODEmulation = 0;
uint32_t BackgroundMode = 0; // 0 is bgOnePiece
uint32_t EnableEnhancedTextureStorage = 0;
uint32_t EnableHiResAltCRC = 0;
uint32_t EnableEnhancedHighResStorage = 0;
uint32_t EnableTxCacheCompression = 0;
uint32_t EnableNativeResFactor = 0;
uint32_t EnableN64DepthCompare = 0;
uint32_t EnableThreadedRenderer = 0;
uint32_t EnableCopyAuxToRDRAM = 0;
uint32_t GLideN64IniBehaviour = 0;

// Overscan options
#define GLN64_OVERSCAN_SCALING "0|1|2|3|4|5|6|7|8|9|10|11|12|13|14|15|16|17|18|19|20|21|22|23|24|25|26|27|28|29|30|31|32|33|34|35|36|37|38|39|40|41|42|43|44|45|46|47|48|49|50"
uint32_t EnableOverscan = 0;
uint32_t OverscanTop = 0;
uint32_t OverscanLeft = 0;
uint32_t OverscanRight = 0;
uint32_t OverscanBottom = 0;

uint32_t EnableFullspeed = 0;
uint32_t CountPerOp = 0;
uint32_t CountPerOpDenomPot = 0;
uint32_t CountPerScanlineOverride = 0;
uint32_t ForceDisableExtraMem = 0;
uint32_t IgnoreTLBExceptions = 0;

extern struct device g_dev;
extern unsigned int r4300_emumode;
extern struct cheat_ctx g_cheat_ctx;

static bool emuThreadRunning = false;
/* Joey64: the game coroutine has been entered (EmuThreadFunction ran). retro_deinit switches into it only then: report 407
 * (Pixel 9 Pro XL, Mali-G715, 0.2.10, 2026-11-30, 7 crashes) failed its Vulkan start, so retro_run never ran; deinit's
 * switch was the coroutine's first, EmuThreadFunction started the core from the top and main_run called gfx.romOpen,
 * never set: a jump to address 0 under retro_deinit. */
static bool game_thread_entered = false;
static pthread_t emuThread;

// after the controller's CONTROL* member has been assigned we can update
// them straight from here...
extern struct
{
    CONTROL *control;
    BUTTONS buttons;
} controller[4];
// ...but it won't be at least the first time we're called, in that case set
// these instead for input_plugin to read.
int pad_pak_types[4];
int pad_present[4] = {1, 1, 1, 1};

static void n64DebugCallback(void* aContext, int aLevel, const char* aMessage)
{
    char buffer[1024];
    snprintf(buffer, 1024, CORE_NAME ": %s\n", aMessage);
    if (log_cb)
        log_cb(RETRO_LOG_INFO, buffer);
}

extern m64p_rom_header ROM_HEADER;

static bool set_variable_visibility(void)
{
    // For simplicity we create a prepared var per plugin, maybe create a macro for this?
    struct retro_core_option_display option_display_gliden64;
    struct retro_core_option_display option_display_angrylion;
    struct retro_core_option_display option_display_parallel_rdp;

    size_t i;
    size_t num_options = 0;
    char **values_buf = NULL;
    struct retro_variable var;
    const char *rdp_plugin_current = "__NULL__";
    bool rdp_plugin_found = false;

    // If option categories are supported but
    // the option update display callback is not,
    // then all options should be shown,
    // i.e. do nothing
    if (CoreOptionCategoriesSupported && !CoreOptionUpdateDisplayCbSupported)
        return false;

    // Get current plugin
    var.key = CORE_NAME "-rdp-plugin";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        rdp_plugin_current = var.value;
        rdp_plugin_found = true;
    }

    // Check if plugin has changed since last
    // call of this function
    if (!strcmp(rdp_plugin_last, rdp_plugin_current))
        return false;

    strlcpy(rdp_plugin_last, rdp_plugin_current, sizeof(rdp_plugin_last));

    // Show/hide options depending on Plugins (Active isn't relevant!)
    if (rdp_plugin_found)
    {
        option_display_gliden64.visible = !strcmp(rdp_plugin_current, "gliden64");
        option_display_angrylion.visible = !strcmp(rdp_plugin_current, "angrylion");
        option_display_parallel_rdp.visible = !strcmp(rdp_plugin_current, "parallel");
    } else {
        option_display_gliden64.visible = option_display_angrylion.visible = option_display_parallel_rdp.visible = true;
    }

    // Determine number of options
    for (;;)
    {
        if (!option_defs_us[num_options].key)
            break;
        num_options++;
    }

    // Copy parameters from option_defs_us array
    for (i = 0; i < num_options; i++)
    {
        const char *key  = option_defs_us[i].key;
        const char *hint = option_defs_us[i].info;
        if (hint)
        {
            // Quick and dirty, its the only consistent naming
            // Otherwise GlideN64 Setting keys will need to be broken again..
            if (!!strstr(hint, "(GLN64)"))
            {
                option_display_gliden64.key = key;
                environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &option_display_gliden64);
            } else if (!!strstr(hint, "(AL)"))
            {
                option_display_angrylion.key = key;
                environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &option_display_angrylion);
            } else if (!!strstr(key, "parallel-rdp")) // Maybe unify it later?
            {
                option_display_parallel_rdp.key = key;
                environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &option_display_parallel_rdp);
            }
        }
    }

    return true;
}

static void setup_variables(void)
{
    bool categoriesSupported = false;
    bool updateDisplayCbSupported = false;
    struct retro_core_options_update_display_callback updateDisplayCb;

    static const struct retro_controller_description port[] = {
        { "Controller", RETRO_DEVICE_JOYPAD },
        { "RetroPad", RETRO_DEVICE_JOYPAD },
    };

    static const struct retro_controller_info ports[] = {
        { port, 2 },
        { port, 2 },
        { port, 2 },
        { port, 2 },
        { 0, 0 }
    };

    libretro_set_core_options(environ_cb, &categoriesSupported);
    if (categoriesSupported)
        CoreOptionCategoriesSupported = 1;

    updateDisplayCb.callback = set_variable_visibility;
    updateDisplayCbSupported = environ_cb(
            RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK,
            &updateDisplayCb);
    if (updateDisplayCbSupported)
        CoreOptionUpdateDisplayCbSupported = 1;

    environ_cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void*)ports);
}

static void cleanup_global_paths()
{
    // Ensure potential leftovers are cleaned up
    if(retro_dd_path_img)
    {
        free(retro_dd_path_img);
        retro_dd_path_img = NULL;
    }

    if(retro_dd_path_rom)
    {
        free(retro_dd_path_rom);
        retro_dd_path_rom = NULL;
    }

    if(retro_transferpak_rom_path)
    {
        free(retro_transferpak_rom_path);
        retro_transferpak_rom_path = NULL;
    }

    if(retro_transferpak_ram_path)
    {
        free(retro_transferpak_ram_path);
        retro_transferpak_ram_path = NULL;
    }
}

static void n64StateCallback(void *Context, m64p_core_param param_type, int new_value)
{
    if(param_type == M64CORE_STATE_LOADCOMPLETE || param_type == M64CORE_STATE_SAVECOMPLETE)
    {
        retro_savestate_complete = true;
        retro_savestate_result = new_value;
    }
}

static bool emu_step_load_data()
{
    log_cb(RETRO_LOG_DEBUG, CORE_NAME ": [EmuThread] M64CMD_ROM_OPEN\n");

    if (game_size == 0 && retro_dd_path_img)
    {
        /* Joey64: 64DD disk with no cartridge */
        if (CoreDoCommand(M64CMD_DISK_OPEN, 0, NULL))
        {
            if (log_cb)
                log_cb(RETRO_LOG_ERROR, CORE_NAME ": failed to open the 64DD disk %s\n", retro_dd_path_img);
            goto load_fail;
        }
    }
    else if(CoreDoCommand(M64CMD_ROM_OPEN, game_size, (void*)game_data))
    {
        if (log_cb)
            log_cb(RETRO_LOG_ERROR, CORE_NAME ": failed to load ROM\n");
        goto load_fail;
    }

    free(game_data);
    game_data = NULL;

    log_cb(RETRO_LOG_DEBUG, CORE_NAME ": [EmuThread] M64CMD_ROM_GET_HEADER\n");

    if(CoreDoCommand(M64CMD_ROM_GET_HEADER, sizeof(ROM_HEADER), &ROM_HEADER))
    {
        if (log_cb)
            log_cb(RETRO_LOG_ERROR, CORE_NAME ": failed to query ROM header information\n");
        goto load_fail;
    }

    return true;

load_fail:
    free(game_data);
    game_data = NULL;
    //stop = 1;

    return false;
}

static void emu_step_initialize(void)
{
    if (emu_initialized)
        return;

    emu_initialized = true;

    plugin_connect_all();
}

/* Joey64 (2026-11-10): a join that fails stops the game instead of playing it alone (Play together v2:
 * the app shows why). The app reads the code from this line: 4 = the room can't be reached (or is not a
 * netplay room of this version), 5 = the room turned us down (that player is taken, the room is full),
 * 6 = our ROM is not the host's. */
static void netplay_join_failed(int code, const char *why)
{
    log_cb(RETRO_LOG_ERROR, "Netplay: can't join (%d): %s\n", code, why);
    CoreDoCommand(M64CMD_NETPLAY_CLOSE, 0, NULL);
    environ_cb(RETRO_ENVIRONMENT_SHUTDOWN, NULL);
}

static void* EmuThreadFunction(void* param)
{
    game_thread_entered = true;
    uint32_t netplay_port = 0;
    uint16_t netplay_player = 1;
    char netplay_host[256] = "";

    initializing = false;

    /* Joey64 (2026-11-10): N64_NETPLAY=<host>:<port>:<player 1-4> (the app sets it from Play together)
     * joins the netplay server there as that player before the game starts. */
    {
        const char *np = getenv("N64_NETPLAY");
        if (np && *np)
        {
            const char *c2 = strrchr(np, ':');
            const char *c1 = NULL;
            for (const char *q = np; q < c2; q++) if (*q == ':') c1 = q;
            if (c1 && c2 && (size_t)(c1 - np) < sizeof(netplay_host))
            {
                memcpy(netplay_host, np, c1 - np);
                netplay_host[c1 - np] = 0;
                netplay_port = (uint32_t)atoi(c1 + 1);
                netplay_player = (uint16_t)atoi(c2 + 1);
                if (netplay_player < 1 || netplay_player > 4) netplay_player = 1;
            }
            else
                log_cb(RETRO_LOG_ERROR, "Netplay: N64_NETPLAY must be host:port:player, got %s\n", np);
        }
    }

    if (netplay_port)
    {
        uint32_t version;
        m64p_error ver = CoreDoCommand(M64CMD_NETPLAY_GET_VERSION, NETPLAY_API_VERSION, &version);
        int failed = 0;
        if (ver != M64ERR_SUCCESS)
        {
            netplay_join_failed(4, "the core's netplay version check failed");
            failed = 1;
        }
        else if (CoreDoCommand(M64CMD_NETPLAY_INIT, netplay_port, netplay_host) != M64ERR_SUCCESS)
        {
            netplay_join_failed(4, "the room can't be reached");
            failed = 1;
        }
        else
        {
            log_cb(RETRO_LOG_INFO, "Netplay: using core version %u, connected to %s:%u\n", version, netplay_host, netplay_port);
            int rom = netplay_check_rom(ROM_SETTINGS.MD5);
            if (rom == 0)
            {
                netplay_join_failed(6, "this ROM is not the host's");
                failed = 1;
            }
            else if (rom < 0)
            {
                netplay_join_failed(4, "the room did not answer the ROM check (not a Joey64 room?)");
                failed = 1;
            }
        }
        if (!failed)
        {
            uint32_t reg_id = 0;
            /* Joey64: a keyed room (the lobby gives each joiner a one-time key for its place) takes a registration
             * from another device only when its id is that key, so the app hands the key to the joiner's core
             * (N64_NETPLAY_KEY, hex) and it is the id as it is; without one, a random id as before */
            const char *key = getenv("N64_NETPLAY_KEY");
            if (key && *key)
                reg_id = (uint32_t)strtoul(key, NULL, 16);
            if (reg_id != 0)
                log_cb(RETRO_LOG_INFO, "Netplay: registering with the lobby's key\n");
            else
            {
                while (reg_id == 0)
                {
#ifdef __MINGW32__
                    rand_s(&reg_id);
#elif defined(__ANDROID__)
                    /* Joey64: rand() is never seeded, so every device drew the same id and the room took a second
                     * device asking for a taken player as that player registering again */
                    reg_id = arc4random();
#else
                    reg_id = rand();
#endif
                }
                reg_id += netplay_player;
            }

            if (CoreDoCommand(M64CMD_NETPLAY_CONTROL_PLAYER, netplay_player, &reg_id) == M64ERR_SUCCESS)
                log_cb(RETRO_LOG_INFO, "Netplay: registered for player %d\n", netplay_player);
            else
            {
                netplay_join_failed(5, "that player is taken or the room is full");
                failed = 1;
            }
        }
        if (failed)
        {
            /* as when the emulator can't start (below): hand control back for good, retro_run then draws nothing */
            if (current_rdp_type == RDP_PLUGIN_GLIDEN64 && EnableThreadedRenderer)
                return NULL;
            for (;;)
                retro_return();
        }
    }

    log_cb(RETRO_LOG_DEBUG, CORE_NAME ": [EmuThread] M64CMD_EXECUTE\n");

    // Runs until CMD_STOP
    m64p_error run = CoreDoCommand(M64CMD_EXECUTE, 0, NULL);

    if(current_rdp_type == RDP_PLUGIN_GLIDEN64 && EnableThreadedRenderer)
    {
        // Unset
        emuThreadRunning = false;
    }
    else
    {
        /* Joey64: as a coroutine this only returns when the emulator could not start (a 64DD disk whose region has no
         * IPL, a cartridge the core turned down); returning from a coroutine crashed retro_run. Ask the frontend to
         * shut down and hand control back for good: retro_run then returns without a frame. */
        if (log_cb)
            log_cb(RETRO_LOG_ERROR, CORE_NAME ": the emulator stopped (%d): the game could not start\n", (int)run);
        environ_cb(RETRO_ENVIRONMENT_SHUTDOWN, NULL);
        for (;;)
            retro_return();
    }

    return NULL;
}

static void reinit_gfx_plugin(void)
{
#ifdef HAVE_PARALLEL_RDP
    if (current_rdp_type == RDP_PLUGIN_PARALLEL)
    {
        const struct retro_hw_render_interface_vulkan *vulkan;
        if (!environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &vulkan) || !vulkan)
        {
            if (log_cb)
                log_cb(RETRO_LOG_ERROR, "Failed to obtain Vulkan interface.\n");
            vulkan = NULL;
        }
        parallel_set_vulkan_interface(vulkan);
        rdram_dma_guard = parallel_dma_guard;
        rdram_read_guard = parallel_read_guard;
        rdram_dma_guard_end = parallel_dma_guard_end;

        // On first context init, the ROM is not loaded yet, so defer initialization of the plugin.
        // On context destroy/resets however, just initialize right away.
        if (!first_context_reset)
            parallel_init();
    }
#endif

    if(first_context_reset)
    {
        first_context_reset = false;
        emu_step_initialize();
    }
}

const char* retro_get_system_directory(void)
{
    const char* dir;
    environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir);

    return dir ? dir : ".";
}


void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb)   { }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
void retro_set_input_poll(retro_input_poll_t cb) { poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { input_cb = cb; }

bool retro_load_game_special(unsigned game_type, const struct retro_game_info *info, size_t num_info)
{
    size_t outSize = 0;
    bool result = false;
    void* gameBuffer = NULL;

    cleanup_global_paths();

    switch(game_type)
    {
        case RETRO_GAME_TYPE_DD:
            if(num_info == 1)
            {
                retro_dd_path_img = strdup(info[0].path);
            }
            else if(num_info == 2)
            {
                retro_dd_path_img = strdup(info[0].path);
                retro_dd_path_rom = strdup(info[1].path);
            } else {
                return false;
            }
            
            log_cb(RETRO_LOG_INFO, "Loading %s...\n", info[0].path);
            
            if (num_info == 1)
            {
               /* Joey64: a disk on its own boots the 64DD IPL with no cartridge (emu_step_load_data opens it with
                * M64CMD_DISK_OPEN). Upstream read info[1] here, past the end of the list. */
               struct retro_game_info none;
               memset(&none, 0, sizeof(none));
               result = retro_load_game(&none);
               break;
            }

            result = load_file(info[1].path, &gameBuffer, &outSize) == file_ok;
            if(result)
            {
               memcpy(&info[1].data, &gameBuffer, sizeof(void*));
               memcpy(&info[1].size, &outSize, sizeof(size_t));
               result = result && retro_load_game(&info[1]);
               
               if(gameBuffer)
               {
                  free(gameBuffer);
                  gameBuffer = NULL;
                  // To prevent potential double free // TODO: revisit later
                  memcpy(&info[1].data, &gameBuffer, sizeof(void*));
               }
            }
            break;
        case RETRO_GAME_TYPE_TRANSFERPAK:
            if(num_info == 3)
            {
                retro_transferpak_ram_path = strdup(info[0].path);
                retro_transferpak_rom_path = strdup(info[1].path);
            } else {
                return false;
            }
            
            log_cb(RETRO_LOG_INFO, "Loading %s...\n", info[0].path);
            log_cb(RETRO_LOG_INFO, "Loading %s...\n", info[1].path);
            log_cb(RETRO_LOG_INFO, "Loading %s...\n", info[2].path);
            result = load_file(info[2].path, &gameBuffer, &outSize) == file_ok;
            if(result)
            {
               memcpy(&info[2].data, &gameBuffer, sizeof(void*));
               memcpy(&info[2].size, &outSize, sizeof(size_t));
               result = result && retro_load_game(&info[2]);
               if(gameBuffer)
               {
                  free(gameBuffer);
                  gameBuffer = NULL;
                  // To prevent potential double free // TODO: revisit later
                  memcpy(&info[2].data, &gameBuffer, sizeof(void*));
               }
            }
            break;
        default:
            return false;
    }

	 return result;
}

void retro_set_environment(retro_environment_t cb)
{
    environ_cb = cb;

    static const struct retro_subsystem_memory_info memory_info_dd[] = {
        { "srm", RETRO_MEMORY_DD },
        {}
    };

    static const struct retro_subsystem_memory_info memory_info_transferpak[] = {
        { "srm", RETRO_MEMORY_TRANSFERPAK },
        {}
    };

    static const struct retro_subsystem_rom_info dd_roms[] = {
        { "Disk", "ndd", true, false, true, memory_info_dd, 1 },
        { "Cartridge", "n64|v64|z64|bin|u1", true, false, true, NULL, 0 },
        {}
    };

    static const struct retro_subsystem_rom_info transferpak_roms[] = {
        { "Gameboy RAM", "ram|sav", true, false, true, NULL, 0 },
        { "Gameboy ROM", "rom|gb|gbc", true, false, true, NULL, 0 },
        { "Cartridge", "n64|v64|z64|bin|u1", true, false, true, memory_info_transferpak, 1 },
        {}
    };

    static const struct retro_subsystem_info subsystems[] = {
        { "N64 Disk Drive", "ndd", dd_roms, 2, RETRO_GAME_TYPE_DD },
        { "N64 Transferpak", "gb", transferpak_roms, 3, RETRO_GAME_TYPE_TRANSFERPAK },
        {}
    };

    environ_cb(RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO, (void*)subsystems);
    environ_cb(RETRO_ENVIRONMENT_GET_CLEAR_ALL_THREAD_WAITS_CB, &environ_clear_thread_waits_cb);
    
    setup_variables();
}

void retro_get_system_info(struct retro_system_info *info)
{
    info->library_name = "Joey64"; /* our fork of Mupen64Plus-Next (libretro/mupen64plus-libretro-nx) */
    info->library_version = "3.0" FLAVOUR_VERSION GIT_VERSION;
    info->valid_extensions = "n64|v64|z64|bin|u1";
    info->need_fullpath = false;
    info->block_extract = false;
}

void retro_get_system_av_info(struct retro_system_av_info *info)
{
    info->geometry.base_width   = retro_screen_width;
    info->geometry.base_height  = retro_screen_height;
    info->geometry.max_width    = retro_screen_width;
    info->geometry.max_height   = retro_screen_height;
    info->geometry.aspect_ratio = retro_screen_aspect;
#ifdef HAVE_PARALLEL_RDP
    if (current_rdp_type == RDP_PLUGIN_PARALLEL)
        parallel_get_geometry(&info->geometry);
#endif
    info->timing.fps = vi_expected_refresh_rate_from_tv_standard(ROM_PARAMS.systemtype);
    info->timing.sample_rate = 44100.0;
}

unsigned retro_get_region (void)
{
    return ((ROM_PARAMS.systemtype == SYSTEM_PAL) ? RETRO_REGION_PAL : RETRO_REGION_NTSC);
}

void copy_file(char * ininame, char * fileName)
{
    const char* filename = ConfigGetSharedDataFilepath(fileName);
    FILE *fp = fopen(filename, "w");
    if (fp != NULL)    {
        fputs(ininame, fp);
        fclose(fp);
    }
}

void retro_init(void)
{
    char* sys_pathname;
    wchar_t w_pathname[PATH_SIZE];
    environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &sys_pathname);
    char pathname[PATH_SIZE];
    strncpy(pathname, sys_pathname, PATH_SIZE);
    if (pathname[(strlen(pathname)-1)] != '/' && pathname[(strlen(pathname)-1)] != '\\')
        strcat(pathname, "/");
    strcat(pathname, "Mupen64plus/");
    mbstowcs(w_pathname, pathname, PATH_SIZE);
    if (!osal_path_existsW(w_pathname) || !osal_is_directory(w_pathname))
        osal_mkdirp(w_pathname);
    copy_file(inifile, "mupen64plus.ini");

    struct retro_log_callback log;
    unsigned colorMode = RETRO_PIXEL_FORMAT_XRGB8888;

    if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log))
        log_cb = log.log;
    else
        log_cb = NULL;

    if (environ_cb(RETRO_ENVIRONMENT_GET_PERF_INTERFACE, &perf_cb))
        perf_get_cpu_features_cb = perf_cb.get_cpu_features;
    else
        perf_get_cpu_features_cb = NULL;

    environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &colorMode);
    environ_cb(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble);
    if(!(current_rdp_type == RDP_PLUGIN_GLIDEN64 && EnableThreadedRenderer))
    {
        initializing = true;

        retro_thread = co_active();
        game_thread = co_create(65536 * sizeof(void*) * 16, (void (*)(void))EmuThreadFunction);
        game_thread_entered = false;
    }

    m64p_error ret = CoreStartup(FRONTEND_API_VERSION, ".", ".", NULL, n64DebugCallback, 0, n64StateCallback);
    if(ret && log_cb)
        log_cb(RETRO_LOG_ERROR, CORE_NAME ": failed to initialize core (err=%i)\n", ret);
}

void retro_deinit(void)
{
    // Prevent yield to game_thread on unsuccessful context request
    if(load_game_successful)
    {
       if(!(current_rdp_type == RDP_PLUGIN_GLIDEN64 && EnableThreadedRenderer))
       {
           CoreDoCommand(M64CMD_STOP, 0, NULL);
           if (game_thread_entered)
              co_switch(game_thread); /* Let the core thread finish */
           else if (log_cb)
              log_cb(RETRO_LOG_INFO, CORE_NAME ": the game never ran: nothing to finish\n");
           CoreDoCommand(M64CMD_ROM_CLOSE, 0, NULL);
       }
    }

    CoreShutdown();
    deinit_audio_libretro();
#ifdef JOEY64_ARMLET
    {
        /* N64_RSP_NATIVE=1 (arMLEt, on by default in Joey64; mupen64plus-rsp-armlet/src/joey64_armlet.c): its validator thread is stopped and joined at RomClosed;
         * this covers a run that ended without it. Nothing when the switch is off. */
        extern void joey64_armlet_shutdown(void);
        joey64_armlet_shutdown();
    }
#endif

    if (perf_cb.perf_log)
        perf_cb.perf_log();

    rdp_plugin_last[0] = '\0';
    CoreOptionCategoriesSupported = 0;
    CoreOptionUpdateDisplayCbSupported = 0;
}

void update_controllers()
{
    struct retro_variable var;

    var.key = CORE_NAME "-pak1";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        int p1_pak = PLUGIN_NONE;
        if (!strcmp(var.value, "rumble"))
            p1_pak = PLUGIN_RAW;
        else if (!strcmp(var.value, "memory"))
            p1_pak = PLUGIN_MEMPAK;
        else if (!strcmp(var.value, "transfer"))
            p1_pak = PLUGIN_TRANSFER_PAK;
        else if (!strcmp(var.value, "bio"))   /* Joey64: the Bio Sensor (Tetris 64) */
            p1_pak = PLUGIN_BIO_PAK;

        // If controller struct is not initialised yet, set pad_pak_types instead
        // which will be looked at when initialising the controllers.
        if (controller[0].control)
            controller[0].control->Plugin = p1_pak;
        else
            pad_pak_types[0] = p1_pak;
    }

    var.key = CORE_NAME "-pak2";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        int p2_pak = PLUGIN_NONE;
        if (!strcmp(var.value, "rumble"))
            p2_pak = PLUGIN_RAW;
        else if (!strcmp(var.value, "memory"))
            p2_pak = PLUGIN_MEMPAK;
        else if (!strcmp(var.value, "transfer"))
            p2_pak = PLUGIN_TRANSFER_PAK;
        else if (!strcmp(var.value, "bio"))   /* Joey64: the Bio Sensor (Tetris 64) */
            p2_pak = PLUGIN_BIO_PAK;

        if (controller[1].control)
            controller[1].control->Plugin = p2_pak;
        else
            pad_pak_types[1] = p2_pak;
    }

    var.key = CORE_NAME "-pak3";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        int p3_pak = PLUGIN_NONE;
        if (!strcmp(var.value, "rumble"))
            p3_pak = PLUGIN_RAW;
        else if (!strcmp(var.value, "memory"))
            p3_pak = PLUGIN_MEMPAK;
        else if (!strcmp(var.value, "transfer"))
            p3_pak = PLUGIN_TRANSFER_PAK;
        else if (!strcmp(var.value, "bio"))   /* Joey64: the Bio Sensor (Tetris 64) */
            p3_pak = PLUGIN_BIO_PAK;

        if (controller[2].control)
            controller[2].control->Plugin = p3_pak;
        else
            pad_pak_types[2] = p3_pak;
    }

    var.key = CORE_NAME "-pak4";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        int p4_pak = PLUGIN_NONE;
        if (!strcmp(var.value, "rumble"))
            p4_pak = PLUGIN_RAW;
        else if (!strcmp(var.value, "memory"))
            p4_pak = PLUGIN_MEMPAK;
        else if (!strcmp(var.value, "transfer"))
            p4_pak = PLUGIN_TRANSFER_PAK;
        else if (!strcmp(var.value, "bio"))   /* Joey64: the Bio Sensor (Tetris 64) */
            p4_pak = PLUGIN_BIO_PAK;

        if (controller[3].control)
            controller[3].control->Plugin = p4_pak;
        else
            pad_pak_types[3] = p4_pak;
    }

    var.key = CORE_NAME "-astick-deadzone";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        astick_deadzone = (int)(atoi(var.value) * 0.01f * 0x8000);

    var.key = CORE_NAME "-astick-sensitivity";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        astick_sensitivity = atoi(var.value);

    var.key = CORE_NAME "-r-cbutton";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        if (!strcmp(var.value, "C1"))
            r_cbutton = RETRO_DEVICE_ID_JOYPAD_A;
        else if (!strcmp(var.value, "C2"))
            r_cbutton = RETRO_DEVICE_ID_JOYPAD_Y;
        else if (!strcmp(var.value, "C3"))
            r_cbutton = RETRO_DEVICE_ID_JOYPAD_B;
        else if (!strcmp(var.value, "C4"))
            r_cbutton = RETRO_DEVICE_ID_JOYPAD_X;
    }

    var.key = CORE_NAME "-l-cbutton";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        if (!strcmp(var.value, "C1"))
            l_cbutton = RETRO_DEVICE_ID_JOYPAD_A;
        else if (!strcmp(var.value, "C2"))
            l_cbutton = RETRO_DEVICE_ID_JOYPAD_Y;
        else if (!strcmp(var.value, "C3"))
            l_cbutton = RETRO_DEVICE_ID_JOYPAD_B;
        else if (!strcmp(var.value, "C4"))
            l_cbutton = RETRO_DEVICE_ID_JOYPAD_X;
    }

    var.key = CORE_NAME "-d-cbutton";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        if (!strcmp(var.value, "C1"))
            d_cbutton = RETRO_DEVICE_ID_JOYPAD_A;
        else if (!strcmp(var.value, "C2"))
            d_cbutton = RETRO_DEVICE_ID_JOYPAD_Y;
        else if (!strcmp(var.value, "C3"))
            d_cbutton = RETRO_DEVICE_ID_JOYPAD_B;
        else if (!strcmp(var.value, "C4"))
            d_cbutton = RETRO_DEVICE_ID_JOYPAD_X;
    }

    var.key = CORE_NAME "-u-cbutton";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        if (!strcmp(var.value, "C1"))
            u_cbutton = RETRO_DEVICE_ID_JOYPAD_A;
        else if (!strcmp(var.value, "C2"))
            u_cbutton = RETRO_DEVICE_ID_JOYPAD_Y;
        else if (!strcmp(var.value, "C3"))
            u_cbutton = RETRO_DEVICE_ID_JOYPAD_B;
        else if (!strcmp(var.value, "C4"))
            u_cbutton = RETRO_DEVICE_ID_JOYPAD_X;
    }

    var.key = CORE_NAME "-alt-map";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        bool alternate_mapping_prev = alternate_mapping;
        alternate_mapping = !strcmp(var.value, "False") ? 0 : 1;

        if (alternate_mapping != alternate_mapping_prev)
            inputGetKeys_default_descriptor();
    }
}

static void update_variables(bool startup)
{
    struct retro_variable var;
    static const char *screen_size_key = CORE_NAME "-43screensize";

    if (startup)
    {
       bool save_state_in_background = true;
       //environ_cb(RETRO_ENVIRONMENT_SET_SAVE_STATE_IN_BACKGROUND, &save_state_in_background);

       var.key = CORE_NAME "-rdp-plugin";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if (!strcmp(var.value, "gliden64"))
          {
            plugin_connect_rdp_api(RDP_PLUGIN_GLIDEN64);
          }
#ifdef HAVE_THR_AL
          else if (!strcmp(var.value, "angrylion"))
          {
             plugin_connect_rdp_api(RDP_PLUGIN_ANGRYLION);
          }
#endif
          else if (!strcmp(var.value, "parallel"))
          {
             plugin_connect_rdp_api(RDP_PLUGIN_PARALLEL);
          }
       }
       else
       {
          plugin_connect_rdp_api(RDP_PLUGIN_GLIDEN64);
       }

       var.key = CORE_NAME "-rsp-plugin";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if (!strcmp(var.value, "hle"))
          {
             // If we use angrylion with hle, we will force parallel if available!
             if(current_rdp_type != RDP_PLUGIN_ANGRYLION && current_rdp_type != RDP_PLUGIN_PARALLEL)
             {
                plugin_connect_rsp_api(RSP_PLUGIN_HLE);
             }
             else
             {
#if defined(HAVE_PARALLEL_RSP)
                plugin_connect_rsp_api(RSP_PLUGIN_PARALLEL);
                log_cb(RETRO_LOG_INFO, "Selected HLE RSP with Angrylion, falling back to Parallel RSP!\n");
#elif defined(HAVE_LLE)
                plugin_connect_rsp_api(RSP_PLUGIN_CXD4);
                log_cb(RETRO_LOG_INFO, "Selected HLE RSP with Angrylion, falling back to CXD4!\n");
#else
                log_cb(RETRO_LOG_INFO, "Requested Angrylion but no LLE RSP available, falling back to GLideN64!\n");
                plugin_connect_rsp_api(RSP_PLUGIN_HLE);
                plugin_connect_rdp_api(RDP_PLUGIN_GLIDEN64);
#endif 
             }
          }
          else if (!strcmp(var.value, "cxd4"))
          {
             plugin_connect_rsp_api(RSP_PLUGIN_CXD4);
          }
          else if (!strcmp(var.value, "parallel"))
          {
             plugin_connect_rsp_api(RSP_PLUGIN_PARALLEL);
          }
       }
       else
       {
          if(current_rdp_type != RDP_PLUGIN_ANGRYLION && current_rdp_type != RDP_PLUGIN_PARALLEL)
          {
                plugin_connect_rsp_api(RSP_PLUGIN_HLE);
          }
          else
          {
#if defined(HAVE_PARALLEL_RSP)
             plugin_connect_rsp_api(RSP_PLUGIN_PARALLEL);
#elif defined(HAVE_LLE)
             plugin_connect_rsp_api(RSP_PLUGIN_CXD4);
#else
             log_cb(RETRO_LOG_INFO, "Requested Angrylion but no LLE RSP available, falling back to GLideN64!\n");
             plugin_connect_rdp_api(RDP_PLUGIN_GLIDEN64);
             plugin_connect_rsp_api(RSP_PLUGIN_HLE);
#endif 
          }
       }
       
#ifdef IOS
       bool can_jit = false;
       if (!environ_cb(RETRO_ENVIRONMENT_GET_JIT_CAPABLE, &can_jit) || !can_jit)
       {
          if(current_rsp_type == RSP_PLUGIN_PARALLEL)
          {
#if defined(HAVE_LLE)
             plugin_connect_rsp_api(RSP_PLUGIN_CXD4);
             log_cb(RETRO_LOG_INFO, "Selected Parallel RSP without JIT, falling back to CXD4!\n");
#else
             log_cb(RETRO_LOG_INFO, "Selected Parallel RSP without JIT, falling back to GLideN64!\n");
             plugin_connect_rsp_api(RSP_PLUGIN_HLE);
             plugin_connect_rdp_api(RDP_PLUGIN_GLIDEN64);
#endif
          }
       }
#endif

       var.key = CORE_NAME "-ThreadedRenderer";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableThreadedRenderer = !strcmp(var.value, "True") ? 1 : 0;
       }
	    
       if(current_rdp_type == RDP_PLUGIN_GLIDEN64 && EnableThreadedRenderer)
       {
          unsigned poll_type_early      = 1; /* POLL_TYPE_EARLY */
          environ_cb(RETRO_ENVIRONMENT_POLL_TYPE_OVERRIDE, &poll_type_early);
       }

       var.key = CORE_NAME "-BilinearMode";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          bilinearMode = !strcmp(var.value, "3point") ? 0 : 1;
       }

       var.key = CORE_NAME "-HybridFilter";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableHybridFilter = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-DitheringPattern";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableDitheringPattern = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-DitheringQuantization";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableDitheringQuantization = !strcmp(var.value, "False") ? 0 : 1;
       }
       
       var.key = CORE_NAME "-RDRAMImageDitheringMode";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if (!strcmp(var.value, "BlueNoise"))
             RDRAMImageDitheringMode = 2; // bdmBlueNoise
          else if (!strcmp(var.value, "MagicSquare"))
             RDRAMImageDitheringMode = 1; // bdmMagicSquare
          else if (!strcmp(var.value, "Bayer"))
             RDRAMImageDitheringMode = 1; // bdmBayer
          else
             RDRAMImageDitheringMode = 0; // bdmDisable
       }
       
       var.key = CORE_NAME "-FXAA";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableFXAA = atoi(var.value);
       }

       var.key = CORE_NAME "-MultiSampling";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          MultiSampling = atoi(var.value);
       }

       var.key = CORE_NAME "-FrameDuping";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableFrameDuping = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-Framerate";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableFullspeed = !strcmp(var.value, "Original") ? 0 : 1;
       }

       var.key = CORE_NAME "-virefresh";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          CountPerScanlineOverride = !strcmp(var.value, "Auto") ? 0 : atoi(var.value);
       }

       var.key = CORE_NAME "-EnableLODEmulation";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableLODEmulation = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-EnableFBEmulation";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableFBEmulation = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-EnableN64DepthCompare";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if (!strcmp(var.value, "Compatible"))
             EnableN64DepthCompare = 2; // dcCompatible
          else if (!strcmp(var.value, "True"))
             EnableN64DepthCompare = 1; // dcFast
          else
             EnableN64DepthCompare = 0; // dcDisable
       }

       var.key = CORE_NAME "-EnableCopyColorToRDRAM";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if (!strcmp(var.value, "TripleBuffer"))
             EnableCopyColorToRDRAM = 3;
          else if (!strcmp(var.value, "Async"))
             EnableCopyColorToRDRAM = 2;
          else if (!strcmp(var.value, "Sync"))
             EnableCopyColorToRDRAM = 1;
          else
             EnableCopyColorToRDRAM = 0;
       }

       var.key = CORE_NAME "-EnableCopyColorFromRDRAM";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableCopyColorFromRDRAM = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-EnableCopyDepthToRDRAM";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if (!strcmp(var.value, "Software"))
             EnableCopyDepthToRDRAM = 2;
          else if (!strcmp(var.value, "FromMem"))
             EnableCopyDepthToRDRAM = 1;
          else
             EnableCopyDepthToRDRAM = 0;
       }

       var.key = CORE_NAME "-EnableHWLighting";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableHWLighting = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-CorrectTexrectCoords";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if (!strcmp(var.value, "Force"))
             CorrectTexrectCoords = 2;
          else if (!strcmp(var.value, "Auto"))
             CorrectTexrectCoords = 1;
          else
             CorrectTexrectCoords = 0;
       }

       var.key = CORE_NAME "-EnableTexCoordBounds";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableTexCoordBounds = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-EnableInaccurateTextureCoordinates";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableInaccurateTextureCoordinates = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-BackgroundMode";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          BackgroundMode = !strcmp(var.value, "OnePiece") ? 0 : 1;
       }

       var.key = CORE_NAME "-EnableNativeResTexrects";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if(!strcmp(var.value, "False") || !strcmp(var.value, "Disabled"))
          {
             enableNativeResTexrects = 0; // NativeResTexrectsMode::ntDisable
          }
          else if(!strcmp(var.value, "Optimized"))
          {
             enableNativeResTexrects = 1; // NativeResTexrectsMode::ntOptimized
          }
          else if(!strcmp(var.value, "Unoptimized"))
          {
             enableNativeResTexrects = 2; // NativeResTexrectsMode::ntUnptimized (Note: upstream typo)
          }
       }

       var.key = CORE_NAME "-txFilterMode";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if (!strcmp(var.value, "Smooth filtering 1"))
             txFilterMode = 1;
          else if (!strcmp(var.value, "Smooth filtering 2"))
             txFilterMode = 2;
          else if (!strcmp(var.value, "Smooth filtering 3"))
             txFilterMode = 3;
          else if (!strcmp(var.value, "Smooth filtering 4"))
             txFilterMode = 4;
          else if (!strcmp(var.value, "Sharp filtering 1"))
             txFilterMode = 5;
          else if (!strcmp(var.value, "Sharp filtering 2"))
             txFilterMode = 6;
          else
             txFilterMode = 0;
       }

       var.key = CORE_NAME "-txEnhancementMode";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if (!strcmp(var.value, "As Is"))
             txEnhancementMode = 1;
          else if (!strcmp(var.value, "X2"))
             txEnhancementMode = 2;
          else if (!strcmp(var.value, "X2SAI"))
             txEnhancementMode = 3;
          else if (!strcmp(var.value, "HQ2X"))
             txEnhancementMode = 4;
          else if (!strcmp(var.value, "HQ2XS"))
             txEnhancementMode = 5;
          else if (!strcmp(var.value, "LQ2X"))
             txEnhancementMode = 6;
          else if (!strcmp(var.value, "LQ2XS"))
             txEnhancementMode = 7;
          else if (!strcmp(var.value, "HQ4X"))
             txEnhancementMode = 8;
          else if (!strcmp(var.value, "2xBRZ"))
             txEnhancementMode = 9;
          else if (!strcmp(var.value, "3xBRZ"))
             txEnhancementMode = 10;
          else if (!strcmp(var.value, "4xBRZ"))
             txEnhancementMode = 11;
          else if (!strcmp(var.value, "5xBRZ"))
             txEnhancementMode = 12;
          else if (!strcmp(var.value, "6xBRZ"))
             txEnhancementMode = 13;
          else
             txEnhancementMode = 0;
       }

       var.key = CORE_NAME "-txFilterIgnoreBG";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          // "Filter background textures; True|False" (true=filter, false=ignore)
          txFilterIgnoreBG = !strcmp(var.value, "False") ? 1 : 0;
       }

       var.key = CORE_NAME "-txHiresEnable";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          txHiresEnable = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-txCacheCompression";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableTxCacheCompression = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-txHiresFullAlphaChannel";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          txHiresFullAlphaChannel = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-MaxHiResTxVramLimit";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          MaxHiResTxVramLimit = atoi(var.value);
       }

       var.key = CORE_NAME "-MaxTxCacheSize";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          MaxTxCacheSize = atoi(var.value);
       }

       var.key = CORE_NAME "-EnableLegacyBlending";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          enableLegacyBlending = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-EnableFragmentDepthWrite";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableFragmentDepthWrite = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-EnableShadersStorage";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableShadersStorage = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-EnableTextureCache";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableTextureCache = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-EnableEnhancedTextureStorage";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableEnhancedTextureStorage = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-EnableEnhancedHighResStorage";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableEnhancedHighResStorage = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-EnableHiResAltCRC";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableHiResAltCRC = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-EnableCopyAuxToRDRAM";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableCopyAuxToRDRAM = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-GLideN64IniBehaviour";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if (!strcmp(var.value, "late"))
             GLideN64IniBehaviour = 0;
          else if (!strcmp(var.value, "early"))
             GLideN64IniBehaviour = 1;
          else if (!strcmp(var.value, "disabled"))
             GLideN64IniBehaviour = -1;
       }

       var.key = CORE_NAME "-cpucore";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if (!strcmp(var.value, "pure_interpreter"))
             r4300_emumode = EMUMODE_PURE_INTERPRETER;
          else if (!strcmp(var.value, "cached_interpreter"))
             r4300_emumode = EMUMODE_INTERPRETER;
          else if (!strcmp(var.value, "dynamic_recompiler"))
             r4300_emumode = EMUMODE_DYNAREC;
       }

       var.key = CORE_NAME "-aspect";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if (!strcmp(var.value, "16:9 adjusted")) {
             AspectRatio = 3; // Aspect::aAdjust
             // `retro_screen_aspect` is calculated on the fly when retrieving the `-169screensize` setting.
             screen_size_key = CORE_NAME "-169screensize";
          } else if (!strcmp(var.value, "16:9")) {
             AspectRatio = 0; // Aspect::aStretch
             screen_size_key = CORE_NAME "-169screensize";
          } else {
             AspectRatio = 1; // Aspect::a43
             retro_screen_aspect = 4.0 / 3.0;
             screen_size_key = CORE_NAME "-43screensize";
          }
       }

       var.key = CORE_NAME "-EnableNativeResFactor";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
         EnableNativeResFactor = atoi(var.value);
       }

       var.key = screen_size_key;
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          sscanf(var.value, "%dx%d", &retro_screen_width, &retro_screen_height);
          if (AspectRatio != 1) // Calculate the correct aspect ratio when using a ratio different than 4:3.
          {
             retro_screen_aspect = (float)retro_screen_width / (float)retro_screen_height;
          }

          // Sanity check... not optimal since we will render at a higher res, but otherwise
          // GLideN64 might blit a bigger image onto a smaller framebuffer
          // This is a recent regression.
          if((retro_screen_width == 320 && retro_screen_height == 240) ||
             (retro_screen_width == 640 && retro_screen_height == 360))
          {
             // Force factor to 1 for low resolutions, unless set manually
             EnableNativeResFactor = !EnableNativeResFactor ? 1 : EnableNativeResFactor;
          }
       }

       // If we use Angrylion, we force 640x480
       // TODO: ?
#ifdef HAVE_THR_AL
       if(current_rdp_type == RDP_PLUGIN_ANGRYLION)
       {
          retro_screen_width = 640;
          retro_screen_height = 480;
          retro_screen_aspect = 4.0 / 3.0;
          AspectRatio = 1; // Aspect::a43
       }
#endif // HAVE_THR_AL

       var.key = CORE_NAME "-CountPerOp";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          CountPerOp = atoi(var.value);
       }
       
       var.key = CORE_NAME "-CountPerOpDenomPot";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          CountPerOpDenomPot = atoi(var.value);
       }

       if(EnableFullspeed)
       {
          CountPerOp = 1; // Force CountPerOp == 1
          if(current_rdp_type == RDP_PLUGIN_GLIDEN64 && !EnableFBEmulation)
             EnableFrameDuping = 1;
       }

#ifdef HAVE_THR_AL
       if(current_rdp_type == RDP_PLUGIN_ANGRYLION)
       {
           // We always want frame duping here, the result will be different from GLideN64
           // This is always prefered here!
           EnableFrameDuping = 1;
       }
#endif // HAVE_THR_AL

       var.key = CORE_NAME "-EnableOverscan";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          EnableOverscan = !strcmp(var.value, "Enabled") ? 1 : 0;
       }

       var.key = CORE_NAME "-OverscanTop";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          OverscanTop = atoi(var.value);
       }

       var.key = CORE_NAME "-OverscanLeft";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          OverscanLeft = atoi(var.value);
       }

       var.key = CORE_NAME "-OverscanRight";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          OverscanRight = atoi(var.value);
       }

       var.key = CORE_NAME "-OverscanBottom";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          OverscanBottom = atoi(var.value);
       }

       var.key = CORE_NAME "-ForceDisableExtraMem";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          ForceDisableExtraMem = !strcmp(var.value, "False") ? 0 : 1;
       }

       var.key = CORE_NAME "-IgnoreTLBExceptions";
       var.value = NULL;
       if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       {
          if (!strcmp(var.value, "False"))
             IgnoreTLBExceptions = 0;
          else if (!strcmp(var.value, "OnlyNotEnabled"))
             IgnoreTLBExceptions = 1;
          else if (!strcmp(var.value, "AlwaysIgnoreTLB"))
             IgnoreTLBExceptions = 2;
       }
    }

#ifdef HAVE_PARALLEL_RDP
    if (current_rdp_type == RDP_PLUGIN_PARALLEL)
    {
        var.key = CORE_NAME "-parallel-rdp-synchronous";
        var.value = NULL;
        if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            parallel_set_synchronous_rdp(!strcmp(var.value, "True"));
        else
            parallel_set_synchronous_rdp(true);

        var.key = CORE_NAME "-parallel-rdp-overscan";
        var.value = NULL;
        if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            parallel_set_overscan_crop(strtol(var.value, NULL, 0));
        else
            parallel_set_overscan_crop(0);

        var.key = CORE_NAME "-parallel-rdp-divot-filter";
        var.value = NULL;
        if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            parallel_set_divot_filter(!strcmp(var.value, "True"));
        else
            parallel_set_divot_filter(true);

        var.key = CORE_NAME "-parallel-rdp-gamma-dither";
        var.value = NULL;
        if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            parallel_set_gamma_dither(!strcmp(var.value, "True"));
        else
            parallel_set_gamma_dither(true);

        var.key = CORE_NAME "-parallel-rdp-vi-aa";
        var.value = NULL;
        if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            parallel_set_vi_aa(!strcmp(var.value, "True"));
        else
            parallel_set_vi_aa(true);

        var.key = CORE_NAME "-parallel-rdp-vi-bilinear";
        var.value = NULL;
        if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            parallel_set_vi_scale(!strcmp(var.value, "True"));
        else
            parallel_set_vi_scale(true);

        var.key = CORE_NAME "-parallel-rdp-dither-filter";
        var.value = NULL;
        if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            parallel_set_dither_filter(!strcmp(var.value, "True"));
        else
            parallel_set_dither_filter(true);

        {
            unsigned upscaling;
            bool super_sampled;
            var.key = CORE_NAME "-parallel-rdp-upscaling";
            var.value = NULL;
            if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            {
                // "3x": 3 across and down. "3x2": 3 across, 2 down, passed as 3 | 2 << 4 (RDP::Upscale).
                char *end;
                upscaling = strtoul(var.value, &end, 0);
                if (end[0] == 'x' && end[1] >= '1' && end[1] <= '9' && upscaling >= 1 && upscaling <= 9 &&
                    upscaling != (unsigned)(end[1] - '0'))
                    upscaling |= (unsigned)(end[1] - '0') << 4;
            }
            else
                upscaling = 1;

            var.key = CORE_NAME "-parallel-rdp-super-sampled-read-back";
            var.value = NULL;
            if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
                super_sampled = !strcmp(var.value, "True");
            else
                super_sampled = false;

            parallel_set_upscaling(upscaling, super_sampled);
        }

        var.key = CORE_NAME "-parallel-rdp-super-sampled-read-back-dither";
        var.value = NULL;
        if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            parallel_set_super_sampled_read_back_dither(!strcmp(var.value, "True"));
        else
            parallel_set_super_sampled_read_back_dither(true);

        var.key = CORE_NAME "-parallel-rdp-downscaling";
        var.value = NULL;
        if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        {
            if (!strcmp(var.value, "disable"))
                parallel_set_downscaling_steps(0);
            else if (!strcmp(var.value, "1/2"))
                parallel_set_downscaling_steps(1);
            else if (!strcmp(var.value, "1/4"))
                parallel_set_downscaling_steps(2);
            else if (!strcmp(var.value, "1/8"))
                parallel_set_downscaling_steps(3);
        }
        else
            parallel_set_downscaling_steps(0);

        var.key = CORE_NAME "-parallel-rdp-native-texture-lod";
        var.value = NULL;
        if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            parallel_set_native_texture_lod(!strcmp(var.value, "True"), !strcmp(var.value, "Auto"));
        else
            parallel_set_native_texture_lod(false, false);

        var.key = CORE_NAME "-parallel-rdp-native-tex-rect";
        var.value = NULL;
        if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            parallel_set_native_tex_rect(!strcmp(var.value, "True"));
        else
            parallel_set_native_tex_rect(true);

        var.key = CORE_NAME "-parallel-rdp-deinterlace-method";
        var.value = NULL;
        if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            parallel_set_interlacing(!strcmp(var.value, "Weave"));
        else
            parallel_set_interlacing(false);
    }
#endif

#ifdef HAVE_THR_AL
    if (current_rdp_type == RDP_PLUGIN_ANGRYLION)
    {
        var.key = CORE_NAME "-angrylion-vioverlay";
        var.value = NULL;

        environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var);

        if (var.value)
        {
           if (!strcmp(var.value, "Filtered"))
           {
              angrylion_set_vi(0);
              angrylion_set_vi_dedither(1);
              angrylion_set_vi_blur(1);
           }
           else if (!strcmp(var.value, "AA+Blur"))
           {
              angrylion_set_vi(0);
              angrylion_set_vi_dedither(0);
              angrylion_set_vi_blur(1);
           }
           else if (!strcmp(var.value, "AA+Dedither"))
           {
              angrylion_set_vi(0);
              angrylion_set_vi_dedither(1);
              angrylion_set_vi_blur(0);
           }
           else if (!strcmp(var.value, "AA only"))
           {
              angrylion_set_vi(0);
              angrylion_set_vi_dedither(0);
              angrylion_set_vi_blur(0);
           }
           else if (!strcmp(var.value, "Unfiltered"))
           {
              angrylion_set_vi(1);
              angrylion_set_vi_dedither(1);
              angrylion_set_vi_blur(1);
           }
           else if (!strcmp(var.value, "Depth"))
           {
              angrylion_set_vi(2);
              angrylion_set_vi_dedither(1);
              angrylion_set_vi_blur(1);
           }
           else if (!strcmp(var.value, "Coverage"))
           {
              angrylion_set_vi(3);
              angrylion_set_vi_dedither(1);
              angrylion_set_vi_blur(1);
           }
        }
        else
        {
           angrylion_set_vi(0);
           angrylion_set_vi_dedither(1);
           angrylion_set_vi_blur(1);
        }

        var.key = CORE_NAME "-angrylion-sync";
        var.value = NULL;

        environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var);

        if (var.value)
        {
           if (!strcmp(var.value, "High"))
              angrylion_set_synclevel(2);
           else if (!strcmp(var.value, "Medium"))
              angrylion_set_synclevel(1);
           else if (!strcmp(var.value, "Low"))
              angrylion_set_synclevel(0);
        }
        else
           angrylion_set_synclevel(0);

        var.key = CORE_NAME "-angrylion-multithread";
        var.value = NULL;

        if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        {
           if (!strcmp(var.value, "all threads"))
              angrylion_set_threads(0);
           else
              angrylion_set_threads(atoi(var.value));
        }
        else
           angrylion_set_threads(0);

        var.key = CORE_NAME "-angrylion-overscan";
        var.value = NULL;

        environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var);

        if (var.value)
        {
           if (!strcmp(var.value, "enabled"))
              angrylion_set_overscan(1);
           else if (!strcmp(var.value, "disabled"))
              angrylion_set_overscan(0);
        }
        else
        {
           angrylion_set_overscan(0);
        }
    }
#endif // HAVE_THR_AL

    update_controllers();

    // Hide irrelevant options
    set_variable_visibility();
}

static void format_saved_memory(void)
{
    format_sram(saved_memory.sram);
    format_eeprom(saved_memory.eeprom, EEPROM_MAX_SIZE);
    format_flashram(saved_memory.flashram);

    for (int i = 0; i < GAME_CONTROLLERS_COUNT; ++i)
    {
      // Generate a random serial ID
      uint32_t serial[6];
      int k;
      for (k = 0; k < 6; ++k)
      {
         serial[k] = xoshiro256pp_next(&l_mpk_idgen);
      }

    format_mempak(saved_memory.mempack + i * MEMPAK_SIZE,
        serial,
        DEFAULT_MEMPAK_DEVICEID,
        DEFAULT_MEMPAK_BANKS,
        DEFAULT_MEMPAK_VERSION);
    }
}

void context_reset(void)
{
    if(current_rdp_type == RDP_PLUGIN_GLIDEN64)
    {
       log_cb(RETRO_LOG_DEBUG, CORE_NAME ": context_reset()\n");
       glsm_ctl(GLSM_CTL_STATE_CONTEXT_RESET, NULL);
       if (!context_setup_first_init)
       {
          glsm_ctl(GLSM_CTL_STATE_SETUP, NULL);
          context_setup_first_init = true;
       }
       // Reinitialize GLideN64's graphics context when the GL context is recreated
       // (e.g., during fullscreen toggle). This is needed because BufferedDrawer uses
       // persistent buffer mappings (GL_MAP_PERSISTENT_BIT) which become invalid when
       // the GL context is destroyed and recreated.
       if (emu_initialized)
       {
          gln64DestroyGfxContext();
          gln64ReinitGfxContext();
       }
    }

    reinit_gfx_plugin();
}

static void context_destroy(void)
{
    if(current_rdp_type == RDP_PLUGIN_GLIDEN64)
    {
       glsm_ctl(GLSM_CTL_STATE_CONTEXT_DESTROY, NULL);
    }
#ifdef HAVE_PARALLEL_RDP
    if (current_rdp_type == RDP_PLUGIN_PARALLEL)
        parallel_deinit();
#endif
}

static bool context_framebuffer_lock(void *data)
{
    //if (!stop)
     //   return false;
    return true;
}

static bool retro_init_vulkan(void)
{
#if defined(HAVE_PARALLEL_RDP)
   hw_render.context_type    = RETRO_HW_CONTEXT_VULKAN;
   hw_render.version_major   = VK_MAKE_VERSION(1, 1, 0);
   hw_render.context_reset   = context_reset;
   hw_render.context_destroy = context_destroy;

   if (!environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw_render))
   {
      if (log_cb)
         log_cb(RETRO_LOG_ERROR, "mupen64plus: libretro frontend doesn't have Vulkan support.\n");
      return false;
   }

   hw_context_negotiation.interface_type = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN;
   hw_context_negotiation.interface_version = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN_VERSION;
   hw_context_negotiation.get_application_info = parallel_get_application_info;
   hw_context_negotiation.create_device = parallel_create_device;
   hw_context_negotiation.destroy_device = NULL;
   if (!environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, &hw_context_negotiation))
   {
      if (log_cb)
         log_cb(RETRO_LOG_ERROR, "mupen64plus: libretro frontend doesn't have context negotiation support.\n");
   }

   return true;
#else
   return false;
#endif
}

/* N64_WIDE (mupen64plus-rsp-armlet/src/hle/f3d.c): what it knows of the game starts over, or is looked at again. Weak: arMLEt is arm64 only. */
extern __attribute__((weak)) void armlet_wide_start(void);
extern __attribute__((weak)) void armlet_wide_loaded(uint32_t h_start, uint32_t v_start, uint32_t y_scale, uint32_t v_sync);

bool retro_load_game(const struct retro_game_info *game)
{
    char* gamePath;
    char* newPath;

    /* here too: only parallel-RSP's start does it, and a game on another RSP plugin would keep the shape of the one before it */
    if (armlet_wide_start)
        armlet_wide_start();

#if defined(HAVE_PARALLEL_RDP)
    {
        struct retro_audio_buffer_status_callback abs = { joey_audio_buffer_status };
        environ_cb(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, &abs);
    }
#endif

    // Workaround for broken subsystem on static platforms
    // Note: game->path can be NULL if loading from a archive
    // Current impl. uses mupen internals so that wouldn't work either way for dd/tpak
    // So we just sanity check
    if(!retro_dd_path_img && game->path)
    {
        gamePath = (char*)game->path;
        newPath = (char*)calloc(1, strlen(gamePath)+5);
        strcpy(newPath, gamePath);
        strcat(newPath, ".ndd");
        FILE* fileTest = fopen(newPath, "r");
        if(!fileTest)
        {
            free(newPath);
        } else {
            fclose(fileTest);
            // Free'd later in Mupen Core
            retro_dd_path_img = newPath;
        }
    }
    
    if (!retro_transferpak_rom_path && game->path)
    {
       gamePath = (char *)game->path;
       newPath = (char *)calloc(1, strlen(gamePath) + 4);
       strcpy(newPath, gamePath);
       strcat(newPath, ".gb");
       FILE *fileTest = fopen(newPath, "r");
       if (!fileTest)
       {
          free(newPath);
       }
       else
       {
          fclose(fileTest);
          // Free'd later in Mupen Core
          retro_transferpak_rom_path = newPath;
 
          // We have a gb rom!
          if (!retro_transferpak_ram_path)
          {
             gamePath = (char *)game->path;
             newPath = (char *)calloc(1, strlen(gamePath) + 5);
             strcpy(newPath, gamePath);
             strcat(newPath, ".sav");
             FILE *fileTest = fopen(newPath, "r");
             if (!fileTest)
             {
                free(newPath);
             }
             else
             {
                fclose(fileTest);
                // Free'd later in Mupen Core
                retro_transferpak_ram_path = newPath;
             }
          }
       }
    }
 
    // Init default vals
    retro_savestate_complete = true;
    load_game_successful = false;

    glsm_ctx_params_t params = {0};
    format_saved_memory();

    update_variables(true);

    if(current_rdp_type == RDP_PLUGIN_GLIDEN64 && EnableThreadedRenderer)
    {
       initializing = true;
       retro_thread = co_active();
       game_thread = co_create(65536 * sizeof(void*) * 16, gln64_thr_gl_invoke_command_loop);
    }

    init_audio_libretro(audio_buffer_size);

    params.context_reset         = context_reset;
    params.context_destroy       = context_destroy;
    params.environ_cb            = environ_cb;
    params.stencil               = false;

    params.framebuffer_lock      = context_framebuffer_lock;
    if (current_rdp_type == RDP_PLUGIN_GLIDEN64 && !glsm_ctl(GLSM_CTL_STATE_CONTEXT_INIT, &params))
    {
        if (log_cb)
            log_cb(RETRO_LOG_ERROR, CORE_NAME ": libretro frontend doesn't have OpenGL support\n");
        return false;
    }

#ifdef HAVE_PARALLEL_RDP
    if (current_rdp_type == RDP_PLUGIN_PARALLEL)
    {
        if (!retro_init_vulkan())
            return false;
    }
#endif

    game_data = NULL;
    game_size = 0;
    if (game->data && game->size)
    {
       game_data = malloc(game->size);
       memcpy(game_data, game->data, game->size);
       game_size = game->size;
    }
    else if (!retro_dd_path_img)
    {
       if (log_cb)
          log_cb(RETRO_LOG_ERROR, CORE_NAME ": no ROM data and no 64DD disk\n");
       return false;
    }

    if (!emu_step_load_data())
        return false;

    if(current_rdp_type == RDP_PLUGIN_GLIDEN64 || current_rdp_type == RDP_PLUGIN_PARALLEL)
    {
       first_context_reset = true;
    }
    else
    {
       // Prevents later emu_step_initialize call
       first_context_reset = false;
       emu_step_initialize();
       /* Additional check for vioverlay not set at start */
       update_variables(false);
    }
    
    load_game_successful = true;

    return true;
}

void retro_unload_game(void)
{
    savestates_ra_release();
    if(current_rdp_type == RDP_PLUGIN_GLIDEN64 && EnableThreadedRenderer)
    {
       environ_clear_thread_waits_cb(1, NULL);
    }

    if(current_rdp_type == RDP_PLUGIN_GLIDEN64 && EnableThreadedRenderer)
    {
       CoreDoCommand(M64CMD_STOP, 0, NULL);

       // Run one more frame to unlock it
       glsm_ctl(GLSM_CTL_STATE_BIND, NULL);
       while(!threaded_gl_safe_shutdown)
       {
          co_switch(game_thread);
       }
       glsm_ctl(GLSM_CTL_STATE_UNBIND, NULL);
    
       pthread_join(emuThread, NULL);

       environ_clear_thread_waits_cb(0, NULL);

       CoreDoCommand(M64CMD_ROM_CLOSE, 0, NULL);
    }

    cleanup_global_paths();
    
    emu_initialized = false;
    context_setup_first_init = false;

    // Reset savestate job var
    retro_savestate_complete = false;
}

/* PGO profile collection: an instrumented build (-fprofile-generate) only writes its profile at exit, which a
 * force-stopped Android app never reaches; with env N64_PGO_FILE=<path prefix> the profile is written every ~10 s
 * to <prefix>-<pid>.tmp and renamed to <prefix>-<pid>.profraw, so a kill mid-write never leaves a corrupt file. */
int __llvm_profile_write_file(void) __attribute__((weak));
void __llvm_profile_set_filename(const char *) __attribute__((weak));
static void pgo_flush(void)
{
    static int frames = -1;
    static char tmp[512], final_path[512];
    if (frames < 0) {
        const char *path = getenv("N64_PGO_FILE");
        frames = 0;
        if (path && __llvm_profile_set_filename) {
            snprintf(tmp, sizeof(tmp), "%s-%d.tmp", path, (int)getpid());
            snprintf(final_path, sizeof(final_path), "%s-%d.profraw", path, (int)getpid());
            __llvm_profile_set_filename(tmp);
        }
    }
    if (tmp[0] && __llvm_profile_write_file && ++frames % 600 == 0 && __llvm_profile_write_file() == 0)
        rename(tmp, final_path);
}

/* Joey64: frames that are thrown away or run again, whose sound stays out of the converter (more at sound_side) */
static uint32_t sound_frame, sound_newest; /* this frame; the newest one that wasn't an extra one */
static int sound_ahead, sound_discarded;   /* muted frames from here on go back to the run-ahead state; this frame */
/* Run-ahead takes a state, runs muted frames and loads it. RetroArch's preemptive frames ask for the same context but take
 * one every frame and load one only when a button changes: a muted frame of theirs is a real one. */
static int sound_runahead = 1, sound_state_open, sound_unheard; /* it is run-ahead; not loaded yet; nothing heard since */
static void sound_frame_start(void);
static void sound_new_moment(void);
void retro_run (void)
{
    libretro_swap_buffer = false;
    static bool updated = false;

    pgo_flush();

    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated)
       update_variables(false);

    if(current_rdp_type == RDP_PLUGIN_GLIDEN64)
    {
       if(EnableThreadedRenderer)
       {
          if(!emuThreadRunning)
          {
             pthread_create(&emuThread, NULL, &EmuThreadFunction, NULL);
             emuThreadRunning = true;
          }
       }
       
       glsm_ctl(GLSM_CTL_STATE_BIND, NULL);
    }

#ifdef HAVE_PARALLEL_RDP
    /* Joey64 run-ahead: a frame without video (GET_AUDIO_VIDEO_ENABLE bit 0 clear) is never shown: parallel-RDP
     * draws it at native size only when N64_RA_NATIVE_HIDDEN=1 (rdp.cpp set_hidden_frame). */
    if (current_rdp_type == RDP_PLUGIN_PARALLEL)
    {
       int av = 3;
       if (!environ_cb(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &av))
          av = 3;
       parallel_set_hidden_frame(av);
    }
#endif

    /* Joey64: a cheat turned off since the last frame: put back what it changed */
    cheat_undo_removed(&g_cheat_ctx, &g_dev.r4300);

    sound_frame_start();
    co_switch(game_thread);
    sound_discarded = 0; /* a save that runs on to where it can be taken: that sound is the next heard frame's */

    /* N64_RDP_ADAPT (dev switch): dento's sleepTime, game time against wall time since the last reset, once a frame. A frame
     * without video (run-ahead's hidden frames) isn't counted; out of +-50 ms (a pause, fast-forward, a state load) it starts over. */
    if (rdp_adapt_enabled())
    {
       static double ad_t0 = -1.0, ad_game = 0.0;
       int av = 3;
       struct timespec ts;
       double now;
       if (!environ_cb(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &av))
          av = 3;
       clock_gettime(CLOCK_MONOTONIC, &ts);
       now = ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
       if (av & 1)
       {
          if (ad_t0 < 0.0) { ad_t0 = now; ad_game = 0.0; }
          else
          {
             double sleep_ms;
             ad_game += 1000.0 / vi_expected_refresh_rate_from_tv_standard(ROM_PARAMS.systemtype);
             sleep_ms = ad_game - (now - ad_t0);
             rdp_adapt_vi(sleep_ms);
             if (sleep_ms < -50.0 || sleep_ms > 50.0) { ad_t0 = now; ad_game = 0.0; }
          }
       }
    }

    if(current_rdp_type == RDP_PLUGIN_GLIDEN64)
    {
       glsm_ctl(GLSM_CTL_STATE_UNBIND, NULL);
    }
    
    if (libretro_swap_buffer)
    {
       if(current_rdp_type == RDP_PLUGIN_GLIDEN64)
       {
          video_cb(RETRO_HW_FRAME_BUFFER_VALID, retro_screen_width, retro_screen_height, 0);
       }
#ifdef HAVE_THR_AL
       else if(current_rdp_type == RDP_PLUGIN_ANGRYLION)
       {
          video_cb(prescale, retro_screen_width, retro_screen_height, screen_pitch);
       }
#endif // HAVE_THR_AL
#ifdef HAVE_PARALLEL_RDP
       else if (current_rdp_type == RDP_PLUGIN_PARALLEL)
       {
           parallel_profile_video_refresh_begin();
           video_cb(parallel_frame_is_valid() ? RETRO_HW_FRAME_BUFFER_VALID : NULL,
                   parallel_frame_width(), parallel_frame_height(), 0);
           parallel_profile_video_refresh_end();
       }
#endif
    }
    else if(EnableFrameDuping)
    {
        // screen_pitch will be 0 for GLN
        video_cb(NULL, retro_screen_width, retro_screen_height, screen_pitch);
    }
#if defined(JOEY64_INTERP_TRACE) && defined(HAVE_PARALLEL_RDP)
    {   /* (developer only, the interpolation study P0) */
        extern int itr_on;
        void itr_present(int swap, int valid, unsigned w, unsigned h, const uint32_t *rdram, uint32_t rdram_size);
        if (itr_on)
            itr_present(libretro_swap_buffer, current_rdp_type == RDP_PLUGIN_PARALLEL && parallel_frame_is_valid(),
                        parallel_frame_width(), parallel_frame_height(), g_dev.rdram.dram, (uint32_t)g_dev.rdram.dram_size);
    }
#endif
}

#ifdef JOEY64_INTERP_TRACE
void itp_reset(const char *why);   /* interpolation P2 (developer builds): no history across these */
#define ITP_RESET(w) itp_reset(w)
#else
#define ITP_RESET(w) ((void)0)
#endif

static void state_hooks(void);

void retro_reset (void)
{
    ITP_RESET("reset");
    /* Joey64 (2026-11-16): a hard reset (power off and on), not the Reset button's soft one. The soft reset raises the
     * pre-NMI interrupt and lets the game run half a second before the NMI reboots it; with parallel-RSP a game's RSP
     * task could then loop inside one recompiled block forever (no CP0 read, so no yield), the CPU never ran again
     * and the NMI that would halt the RSP never came: Banjo-Kazooie and Mario Kart 64 hung at 100% on the emulation
     * thread (Odin 2 Portal). RetroArch users report the same Restart freeze (forums.libretro.com/t/45983, where
     * sonninnos proposed this change). Cartridge saves stay (flash, SRAM, EEPROM aren't cleared by poweron).
     * Dev env N64_SOFT_RESET=1: the soft reset as before. */
    const char *soft = getenv("N64_SOFT_RESET");
    sound_new_moment();
    if (armlet_wide_start)
        armlet_wide_start();
    cheat_originals_forget();
    state_hooks(); /* reset_hard_handler waits for the RDP before it clears RDRAM */
    CoreDoCommand(M64CMD_RESET, soft && *soft == '1' ? 0 : 1, (void*)0);
}

void *retro_get_memory_data(unsigned type)
{
    switch (type)
    {
        case RETRO_MEMORY_SYSTEM_RAM: return g_dev.rdram.dram;
        case RETRO_MEMORY_TRANSFERPAK:
        case RETRO_MEMORY_DD:
        case RETRO_MEMORY_SAVE_RAM:   return &saved_memory;
    }
    return NULL;
}

size_t retro_get_memory_size(unsigned type)
{
    switch (type)
    {
        case RETRO_MEMORY_SYSTEM_RAM:  return RDRAM_MAX_SIZE;
        case RETRO_MEMORY_TRANSFERPAK:
        case RETRO_MEMORY_DD:
        case RETRO_MEMORY_SAVE_RAM:    return sizeof(saved_memory);
    }

    return 0;
}

size_t retro_serialize_size (void)
{
    return 16788288 + 1024 + 4 + 4096;
}

/* Joey64 (run-ahead, 2026-11-09): when the game thread waits at the end of a frame (new_vi), a state is taken or
 * loaded right here, with no instruction run in between. The state job instead ran the game on to its next
 * interrupt first (and a load then started from a point a little past the frame's end), so taking and loading
 * a state every frame changed the game: Pokemon Snap and Mario Kart 64 froze, SM64 drifted. N64_STATE_DIRECT=0
 * keeps the job. Not with GLideN64's threaded renderer, whose game thread doesn't wait in new_vi. */
extern int g_at_frame_edge;

/* Joey64 (run-ahead): a state the frontend takes for run-ahead and loads back into this same core
(GET_SAVESTATE_CONTEXT = RUNAHEAD_SAME_INSTANCE) may be taken while an RSP task is still running: what parallel-RSP
keeps outside the core's state (its registers) and the task flags go into ra_side, which the next such load puts
back. Before, those frames went without run-ahead (about 5% in SM64: a repeated picture, then a jump). Every
run-ahead state carries them, so the extra frames' RSP register changes don't stay either. N64_RA_RSP=0: the old
way (no state while a task runs); on parallel-RDP no run-ahead state at all (ra_rdp_unprotected). */
#ifdef HAVE_PARALLEL_RSP
size_t parallel_rsp_state_size(void);
void parallel_rsp_state_save(void *out);
void parallel_rsp_state_load(const void *in);
#else
static size_t parallel_rsp_state_size(void) { return (size_t)-1; }
static void parallel_rsp_state_save(void *out) { (void)out; }
static void parallel_rsp_state_load(const void *in) { (void)in; }
#endif
size_t hle_ra_state_size(void);
void hle_ra_state_save(void *out);
void hle_ra_state_load(const void *in);
static struct { int valid; uint32_t gen, task_locked, unsafe, task_intr; unsigned char rsp[2048];
   struct sp_dma sp_fifo[SP_DMA_FIFO_SIZE]; struct ai_dma ai_fifo[AI_DMA_FIFO_SIZE]; unsigned ai_format_changed; } ra_side;
/* The sound beside every run-ahead and rollback state, whatever the RSP: the converter's rate (audio_backend_libretro.c),
 * the sound sent early (ai_controller.c) and the frame's number, which tells a frame that runs again from a new one. */
#define RB_SIDE_SLOTS 64 /* states the frontend can hold at once */
int libretro_audio_rate(void);
void libretro_audio_rate_restore(int rate);
static struct { uint32_t gen, frame; int rate; unsigned early_size; unsigned char early[0x8100]; } sound_side[RB_SIDE_SLOTS];
_Static_assert(sizeof(sound_side[0].early) >= 0x8000 + 128, "ai_controller.c: the copy and its counters");
static bool ra_context(void)
{
   int ctx = 0;
   return environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &ctx) && ctx == RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_INSTANCE;
}
int libretro_audio_muted(void)
{
   int av = 3;
   return environ_cb && environ_cb(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &av) && !(av & 2);
}
int libretro_audio_discarded(void) { return sound_discarded; }
static void sound_frame_start(void)
{
   const int muted = libretro_audio_muted();
   sound_frame++;
   if (!muted)
      sound_ahead = sound_unheard = 0;
   sound_discarded = muted && (sound_ahead || (int32_t)(sound_frame - sound_newest) <= 0);
   if (!sound_discarded)
      sound_newest = sound_frame;
}
static void sound_side_save(uint32_t gen)
{
   typeof(sound_side[0]) *s = &sound_side[gen % RB_SIDE_SLOTS];
   s->gen = gen;
   s->frame = sound_frame;
   s->rate = libretro_audio_rate();
   s->early_size = ai_early_state_size();
   if (s->early_size > sizeof(s->early))
      s->early_size = 0;
   if (s->early_size)
      ai_early_state_save(s->early);
   if (ra_context())
   {
      if (sound_state_open)
         sound_runahead = 0;
      sound_ahead = sound_runahead;
      sound_state_open = sound_unheard = 1;
   }
}
/* a state the user loads, a reset: another moment */
static void sound_new_moment(void)
{
   sound_ahead = sound_state_open = 0;
   sound_newest = sound_frame;
}
static void sound_side_load(uint32_t gen)
{
   typeof(sound_side[0]) *s = &sound_side[gen % RB_SIDE_SLOTS];
   if (!gen || s->gen != gen) /* not one of ours */
   {
      sound_new_moment();
      return;
   }
   if (ra_context())
      sound_runahead = sound_state_open && sound_unheard;
   sound_ahead = sound_state_open = 0;
   sound_frame = s->frame;
   libretro_audio_rate_restore(s->rate);
   if (s->early_size)
      ai_early_state_load(s->early);
}
/* the state file holds neither the RSP's DMA queue nor the audio queue's addresses (the loader guesses those) */
static bool ra_same_instance(void)
{
   static int on = -1;
   int ctx = 0;
   if (on < 0)
   {
      const char *e = getenv("N64_RA_RSP");
      on = !(e && e[0] == '0') && parallel_rsp_state_size() <= sizeof(ra_side.rsp);
   }
   return on && current_rsp_type == RSP_PLUGIN_PARALLEL
       && environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &ctx) && ctx == RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_INSTANCE;
}

/* audit 3 part 6b L4 (2026-11-11): a run-ahead state on parallel-RDP needs the RDP wait (savestates_rdp_settle) and
 * the RDP's own state kept and put back (parallel_ra_state), and both come with ra_same_instance: parallel-RSP,
 * N64_RA_RSP not 0, and its state fitting ra_side.rsp. Without them the extra frames' late GPU copy-back and the RDP
 * registers, TMEM and noise seed they changed would stay in the real frame, so retro_serialize takes no run-ahead
 * state then: the frontend runs that frame without run-ahead, as with an RSP task running. The app always pairs
 * parallel-RDP with parallel-RSP; this is for N64_RA_RSP=0 and a parallel-RSP state that outgrows ra_side.rsp. */
static bool ra_rdp_unprotected(void)
{
#if !defined(_WIN32)
   int ctx = 0;
   if (current_rdp_type != RDP_PLUGIN_PARALLEL || ra_same_instance())
      return false;
   return environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &ctx) && ctx == RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_INSTANCE;
#else
   return false;
#endif
}

/* The HLE audio lists' state (hle_ra_state_*), for any RSP: HLE audio under parallel-RSP, and the HLE RSP that
 * GLideN64 runs with (ra_same_instance is parallel-RSP only). N64_RA_HLE=0 leaves it out. */
static struct { int valid; uint32_t gen; unsigned char buf[0x3000]; } ra_hle;
static bool ra_hle_context(void)
{
   static int on = -1;
   int ctx = 0;
   if (on < 0)
   {
      const char *e = getenv("N64_RA_HLE");
      on = !(e && e[0] == '0') && hle_ra_state_size() <= sizeof(ra_hle.buf);
   }
   return on && environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &ctx) && ctx == RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_INSTANCE;
}

static bool state_direct(int load)
{
   static int on = -1;
   if (on < 0)
   {
      const char *e = getenv("N64_STATE_DIRECT"); /* 0 off, s saves only, l loads only (debug) */
      on = !e || !e[0] ? 3 : e[0] == '0' ? 0 : e[0] == 's' ? 1 : e[0] == 'l' ? 2 : 3;
   }
   return (on & (load ? 2 : 1)) && g_at_frame_edge && !(current_rdp_type == RDP_PLUGIN_GLIDEN64 && EnableThreadedRenderer);
}

/* GET_SAVESTATE_CONTEXT NORMAL (or a frontend without it): a state the user keeps, not run-ahead's or netplay's */
static bool state_context_normal(void)
{
   int ctx = RETRO_SAVESTATE_CONTEXT_NORMAL;
   if (!environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &ctx))
      return true;
   return ctx == RETRO_SAVESTATE_CONTEXT_NORMAL;
}

/* audit 3 L2 (2026-11-11): which run-ahead state ra_side and ra_hle go with. retro_serialize writes a new number into
 * the state (savestates_ra_gen, the mark's fourth word) and keeps it with them; a load puts them back only with the
 * state that has it, so a second buffer (rollback) never gets another state's RSP registers. */
static uint32_t ra_gen_next;

/* savestates_rsp_regs: parallel-RSP's registers for a state file, the same bytes ra_side keeps */
static size_t state_rsp_regs(void *buf, int restore)
{
   if (buf && restore)
      parallel_rsp_state_load(buf);
   else if (buf)
      parallel_rsp_state_save(buf);
   return parallel_rsp_state_size();
}

/* Copy-on-write run-ahead states (savestates.c) need smart sync's record of what the RDP draws. Either way run-ahead's
 * take and put back wait for the RDP first (savestates_rdp_settle): smart sync's settle, or on async parallel-RDP
 * (Mali's default) a wait for all queued work, so no copy-back of what an extra frame drew lands in RDRAM after the
 * put back (audit 3 M2, 2026-11-11: async had no wait at all, and once set the settle stayed set). */
static void state_hooks(void)
{
   savestates_rsp_regs = current_rsp_type == RSP_PLUGIN_PARALLEL ? state_rsp_regs : NULL;
   savestates_rdp_scissor = current_rdp_type == RDP_PLUGIN_PARALLEL ? parallel_state_scissor : NULL;
#if !defined(_WIN32)
   savestates_load_settle = current_rdp_type == RDP_PLUGIN_PARALLEL ? parallel_state_settle : NULL;
#endif
}

static int ra_cow_allowed(void)
{
#if !defined(_WIN32)
   if (current_rdp_type == RDP_PLUGIN_PARALLEL)
   {
      savestates_rdp_settle = parallel_ra_settle;
      return parallel_smart_on() ? 1 : 0;
   }
#endif
   savestates_rdp_settle = NULL;
   return 0;
}

/* Joey64 netplay rollback prototype (2026-11-24): GET_SAVESTATE_CONTEXT ROLLBACK_NETPLAY. The app keeps many and
 * loads one from several frames back, so none of run-ahead's one-step shortcuts: a full RDRAM copy (no copy-on-write),
 * no RSP side copy (a state with an RSP task running is refused; the app goes back to an earlier one), the RDP's
 * drawing settled into RDRAM before the take and the put back. The RDP's own hidden state (registers, TMEM) isn't
 * kept: a known gap of the prototype, it changes the picture only. */
#define KEPT_CONTEXT 0x6400
static bool rb_context(void)
{
   int ctx = 0;
   return environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &ctx) && (ctx == RETRO_SAVESTATE_CONTEXT_ROLLBACK_NETPLAY || (ctx & ~0xff) == KEPT_CONTEXT);
}
/* Run-ahead's kept states (preemptive frames): as rollback's, with the RDP's own state kept too. The app says which of its
 * states this is (KEPT_CONTEXT + 0 to 7), so there are as many copies as states. The slot + 1; 0: another context. */
static unsigned kept_slot(void)
{
   int ctx = 0;
   if (current_rdp_type != RDP_PLUGIN_PARALLEL || !environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &ctx) || (ctx & ~0xff) != KEPT_CONTEXT)
      return 0;
   return (ctx & 7) + 1;
}
static uint32_t kept_gen[8 + 1];
static int rb_ra_context(void)
{
   /* Joey64 (2026-11-24): with smart sync, mode 3: RDRAM copied by a worker after the take (savestates.c ss_cow).
    * N64_RB_COW=0: the full copy on the emulation thread. */
   static int cow = -1;
   if (cow < 0) { const char *e = getenv("N64_RB_COW"); cow = !(e && e[0] == '0'); }
   return ra_cow_allowed() && cow ? 3 : 1; /* (ra_cow_allowed sets savestates_rdp_settle) */
}
/* What a state file leaves out (the RSP's registers and DMA queue, the audio queue, the HLE audio lists), kept for
 * each rollback state by its number (savestates_ra_gen) and put back with it: the loader's guesses changed when
 * audio interrupts came, and the games went out of step. */
extern int joey64_rsp_task_intr; /* rsp_core.c: an SP interrupt the task raised, for the coming SP event */
static struct { uint32_t gen, task_locked, unsafe, task_intr; int rsp_ok, hle_ok; unsigned char rsp[2048];
   struct sp_dma sp_fifo[SP_DMA_FIFO_SIZE]; struct ai_dma ai_fifo[AI_DMA_FIFO_SIZE]; unsigned ai_format_changed;
   unsigned char hle[0x3000]; } rb_side[RB_SIDE_SLOTS];
static void rb_side_save(uint32_t gen)
{
   typeof(rb_side[0]) *s = &rb_side[gen % RB_SIDE_SLOTS];
   s->gen = gen;
   s->task_locked = g_dev.sp.rsp_task_locked;
   s->unsafe = g_dev.r4300.cp0.interrupt_unsafe_state;
   s->task_intr = joey64_rsp_task_intr;
   s->rsp_ok = current_rsp_type == RSP_PLUGIN_PARALLEL && parallel_rsp_state_size() <= sizeof(s->rsp);
   if (s->rsp_ok)
      parallel_rsp_state_save(s->rsp);
   s->hle_ok = hle_ra_state_size() <= sizeof(s->hle);
   if (s->hle_ok)
      hle_ra_state_save(s->hle);
   memcpy(s->sp_fifo, g_dev.sp.fifo, sizeof(s->sp_fifo));
   memcpy(s->ai_fifo, g_dev.ai.fifo, sizeof(s->ai_fifo));
   s->ai_format_changed = g_dev.ai.samples_format_changed;
}
static void rb_side_load(uint32_t gen)
{
   typeof(rb_side[0]) *s = &rb_side[gen % RB_SIDE_SLOTS];
   if (!gen || s->gen != gen)
      return;
   g_dev.sp.rsp_task_locked = s->task_locked;
   g_dev.r4300.cp0.interrupt_unsafe_state = s->unsafe;
   joey64_rsp_task_intr = s->task_intr;
   if (s->rsp_ok)
      parallel_rsp_state_load(s->rsp);
   if (s->hle_ok)
      hle_ra_state_load(s->hle);
   memcpy(g_dev.sp.fifo, s->sp_fifo, sizeof(s->sp_fifo));
   memcpy(g_dev.ai.fifo, s->ai_fifo, sizeof(s->ai_fifo));
   g_dev.ai.samples_format_changed = s->ai_format_changed;
}

/* This save is a moment of the frontend's rewind recording. Asked with a call of our own, since GET_SAVESTATE_CONTEXT has no
 * value for it; a frontend that doesn't know the call (RetroArch) isn't asked again, and all its saves wait for the RDP. */
#define JOEY64_ENVIRONMENT_GET_REWIND_SAVE (RETRO_ENVIRONMENT_PRIVATE | 0x64)
static int rewind_save(void)
{
   static int known = 1;
   int on = 0;
   if (known && !environ_cb(JOEY64_ENVIRONMENT_GET_REWIND_SAVE, &on))
      known = on = 0;
   return on;
}

/* A speculative frame can write to a disk or a Transfer Pak save, or consume
 * microphone input. Loading the earlier state cannot undo these effects.
 * Check the frontend's context before touching the state or its side data. */
extern int joey64_own_files(void);
static bool ra_external_io(void)
{
   int ctx = RETRO_SAVESTATE_CONTEXT_NORMAL;
   if (!environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &ctx))
      return false;
   if (ctx != RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_INSTANCE &&
       ctx != RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_BINARY &&
       (ctx & ~0xff) != KEPT_CONTEXT)
      return false;
   return (Controls[3].Present && Controls[3].Type == CONT_TYPE_VRU) || joey64_own_files() != 0;
}

bool retro_serialize(void *data, size_t size)
{
   if (initializing || ra_external_io())
      return false;
   state_hooks();
   savestates_rewind_save = rewind_save();
   /* both ways below write the whole state into data (audit 3 L3: a guard, the host always passes this size) */
   if (!data || size < retro_serialize_size())
      return false;
   if (ra_rdp_unprotected())
   {
      static int logged;
      if (!logged++)
         log_cb(RETRO_LOG_WARN, CORE_NAME ": no run-ahead states on parallel-RDP without parallel-RSP's run-ahead state (RSP plugin %d, N64_RA_RSP, its state %u bytes for %u)\n",
                (int)current_rsp_type, (unsigned)parallel_rsp_state_size(), (unsigned)sizeof(ra_side.rsp));
      return false;
   }

   if (state_direct(0))
   {
      bool ok, hle_ctx;
      /* An RSP task still running at the frame's end (interrupt_unsafe_state) isn't in a state: the job waits until
       * it's done, past the frame's end, and a state taken now loses the task (the game then waits for it for good:
       * SM64 froze). Run-ahead's own state isn't taken now, then: the frontend runs this frame without run-ahead.
       * Any other (a quit save, a slot, recovery, rewind: GET_SAVESTATE_CONTEXT NORMAL) goes to the job below, which
       * waits for a safe point (audit 3 H1, 2026-11-11: those were refused too; none came up in 15 bench scenes, about
       * 27,000 frame-end states, but a refused quit save would fail and Continue then resume the older one). */
      static unsigned tried, unsafe, unsafe_cpu, rdp_part, to_job;
      const bool same = ra_same_instance();
      const bool normal = state_context_normal();
      if (++tried >= 600)
      {
         if (unsafe || unsafe_cpu || rdp_part || to_job)
            log_cb(RETRO_LOG_INFO, CORE_NAME ": state at the frame's end: of %u, refused %u with an RSP task running, %u inside a CPU instruction, %u with a display list in part; %u normal saves taken by the job instead\n", tried, unsafe, unsafe_cpu, rdp_part, to_job);
         tried = unsafe = unsafe_cpu = rdp_part = to_job = 0;
      }
      if (g_dev.r4300.cp0.interrupt_unsafe_state && !(same && g_dev.r4300.cp0.interrupt_unsafe_state == INTR_UNSAFE_RSP))
      {
         if (normal) { to_job++; goto job; }
         if (g_dev.r4300.cp0.interrupt_unsafe_state & INTR_UNSAFE_R4300) unsafe_cpu++; else unsafe++;
         return false;
      }
      /* parallel-RDP keeps a display list that arrived in part outside the state: after a load the next part would
       * be added to whatever the extra frames left there. A guard: no game tested has had one at the frame's end. */
      if (current_rdp_type == RDP_PLUGIN_PARALLEL && parallel_pending_commands() > 0)
      {
         if (normal) { to_job++; goto job; }
         rdp_part++;
         return false;
      }
      retro_savestate_result = 0;
      if (current_rdp_type == RDP_PLUGIN_GLIDEN64)
         glsm_ctl(GLSM_CTL_STATE_BIND, NULL);
      hle_ctx = ra_hle_context();
      const bool rb = !same && rb_context();
      /* A failed allocation in the command worker would be too late.
       * Refuse before saving memory or starting any speculative work. */
      const unsigned slot = rb ? kept_slot() : 0;
      if (current_rdp_type == RDP_PLUGIN_PARALLEL && (same || slot) && !parallel_ra_prepare(slot))
         return false;
      const bool ra = ra_context();
      savestates_ra_gen = 0;
      if (same || hle_ctx || rb || ra)
      {
         if (++ra_gen_next == 0) ++ra_gen_next;
         savestates_ra_gen = ra_gen_next;
      }
      savestates_ra_context = same ? 1 + ra_cow_allowed() : rb_context() ? rb_ra_context() : 0;
      ok = savestates_save_m64p(&g_dev, data) && retro_savestate_result;
      savestates_ra_context = 0;
      ra_side.valid = 0;
      ra_hle.valid = 0;
      if (ok && (ra || rb))
         sound_side_save(savestates_ra_gen);
      if (ok && hle_ctx)
      {
         hle_ra_state_save(ra_hle.buf);
         ra_hle.gen = savestates_ra_gen;
         ra_hle.valid = 1;
      }
      if (ok && same)
      {
         ra_side.task_locked = g_dev.sp.rsp_task_locked;
         ra_side.unsafe = g_dev.r4300.cp0.interrupt_unsafe_state;
         ra_side.task_intr = joey64_rsp_task_intr;
         parallel_rsp_state_save(ra_side.rsp);
         memcpy(ra_side.sp_fifo, g_dev.sp.fifo, sizeof(ra_side.sp_fifo));
         memcpy(ra_side.ai_fifo, g_dev.ai.fifo, sizeof(ra_side.ai_fifo));
         ra_side.ai_format_changed = g_dev.ai.samples_format_changed;
         /* what parallel-RDP holds outside RDRAM (registers, TMEM, coverage bits, noise seed): the extra frames change it */
         if (current_rdp_type == RDP_PLUGIN_PARALLEL)
            parallel_ra_state(0);
         ra_side.gen = savestates_ra_gen;
         ra_side.valid = 1;
      }
      if (ok && rb)
         rb_side_save(savestates_ra_gen);
      if (ok && slot)
      {
         parallel_ra_state_slot(0, slot);
         kept_gen[slot] = savestates_ra_gen;
      }
      savestates_ra_gen = 0;
      if (current_rdp_type == RDP_PLUGIN_GLIDEN64)
         glsm_ctl(GLSM_CTL_STATE_UNBIND, NULL);
      retro_savestate_complete = true;
      return ok;
   }

job:
   ai_early_job(!state_context_normal());
   retro_savestate_complete = false;
   retro_savestate_result = 0;

   savestates_set_job(savestates_job_save, savestates_type_m64p, data);

   if (current_rdp_type == RDP_PLUGIN_GLIDEN64)
   {
      if(EnableThreadedRenderer)
      {
         // Ensure the Audio driver is on (f.e. menu sounds off)
         environ_clear_thread_waits_cb(1, NULL);
      }
      glsm_ctl(GLSM_CTL_STATE_BIND, NULL);
   }

   while (!retro_savestate_complete)
   {
      co_switch(game_thread);
   }

   if (current_rdp_type == RDP_PLUGIN_GLIDEN64)
   {
      glsm_ctl(GLSM_CTL_STATE_UNBIND, NULL);
   }

   return !!retro_savestate_result;
}

bool retro_unserialize(const void *data, size_t size)
{
   if (initializing || ra_external_io())
      return false;
   ITP_RESET("state load");
   state_hooks();

   /* the loader copies a 44-byte header (magic, version, ROM MD5) from data without knowing its size */
   if (!data || size < 44 || memcmp(data, "M64+SAVE", 8) != 0)
      return false;
   /* Joey64: and then the body for its version (savestates_load_m64p, libretro path): 16788244 bytes of state,
    * the 1024-byte event queue, from 1.1 4 bytes of using_tlb, from 1.2 4096 bytes of extra state. A shorter
    * buffer (a state file cut short) was read past its end. */
   {
      const unsigned char *h = (const unsigned char *)data;
      uint32_t version = ((uint32_t)h[8] << 24) | ((uint32_t)h[9] << 16) | ((uint32_t)h[10] << 8) | h[11];
      size_t need = 44 + 16788244 + 1024;
      if (version >= 0x00010100) need += 4;
      if (version >= 0x00010200) need += 4096;
      if (size < need)
         return false;
   }

   if (state_direct(1))
   {
      int ret;
      uint32_t gen;
      if (current_rdp_type == RDP_PLUGIN_GLIDEN64)
         glsm_ctl(GLSM_CTL_STATE_BIND, NULL);
      savestates_ra_context = ra_same_instance() ? 1 + ra_cow_allowed() : rb_context() ? rb_ra_context() : 0;
      ret = savestates_load_m64p(&g_dev, data);
      savestates_ra_context = 0;
      /* ra_side and ra_hle only with the run-ahead state they were taken with (audit 3 L2) */
      gen = ret ? savestates_loaded_gen : 0;
      if (ret && !ra_same_instance() && !rb_context() && armlet_wide_loaded)
         armlet_wide_loaded(g_dev.vi.regs[VI_H_START_REG], g_dev.vi.regs[VI_V_START_REG], g_dev.vi.regs[VI_Y_SCALE_REG], g_dev.vi.regs[VI_V_SYNC_REG]);
      /* the run-ahead state just taken: its RSP registers and task flags (the loader clears the flags) */
      if (ret && gen && ra_side.valid && ra_side.gen == gen && ra_same_instance())
      {
         g_dev.sp.rsp_task_locked = ra_side.task_locked;
         g_dev.r4300.cp0.interrupt_unsafe_state = ra_side.unsafe;
         joey64_rsp_task_intr = ra_side.task_intr;
         parallel_rsp_state_load(ra_side.rsp);
         memcpy(g_dev.sp.fifo, ra_side.sp_fifo, sizeof(ra_side.sp_fifo));
         memcpy(g_dev.ai.fifo, ra_side.ai_fifo, sizeof(ra_side.ai_fifo));
         g_dev.ai.samples_format_changed = ra_side.ai_format_changed;
      }
      if (ret && gen && ra_hle.valid && ra_hle.gen == gen && ra_hle_context())
         hle_ra_state_load(ra_hle.buf);
      if (ret && (ra_context() || rb_context()))
         sound_side_load(gen);
      else if (ret)
         sound_new_moment();
      if (ret && gen && rb_context())
         rb_side_load(gen);
      /* states at the frame's end are taken with no display list in part (retro_serialize): none now either */
      if (ret && current_rdp_type == RDP_PLUGIN_PARALLEL)
      {
         parallel_drop_pending_commands();
         if (gen && ra_side.valid && ra_side.gen == gen && ra_same_instance())
            parallel_ra_state(1);
         else if (gen && kept_slot() && kept_gen[kept_slot()] == gen)
            parallel_ra_state_slot(1, kept_slot());
      }
      if (current_rdp_type == RDP_PLUGIN_GLIDEN64)
         glsm_ctl(GLSM_CTL_STATE_UNBIND, NULL);
      retro_savestate_complete = true;
      retro_savestate_result = ret;
      return ret != 0;
   }

   retro_savestate_complete = false;
   retro_savestate_result = 0;

   ai_early_job(!state_context_normal());
   savestates_set_job(savestates_job_load, savestates_type_m64p, data);

   if (current_rdp_type == RDP_PLUGIN_GLIDEN64)
   {
      if(EnableThreadedRenderer)
      {
         // Ensure the Audio driver is on (f.e. menu sounds off)
         environ_clear_thread_waits_cb(1, NULL);
      }
      glsm_ctl(GLSM_CTL_STATE_BIND, NULL);
   }

   while (!retro_savestate_complete)
   {
      co_switch(game_thread);
   }

   if (current_rdp_type == RDP_PLUGIN_GLIDEN64)
   {
      glsm_ctl(GLSM_CTL_STATE_UNBIND, NULL);
   }

   if (retro_savestate_result && state_context_normal())
      sound_new_moment();

   /* the load's own result (0 for another ROM's state or an incompatible version), as retro_serialize does */
   return !!retro_savestate_result;
}

//Needed to be able to detach controllers for Lylat Wars multiplayer
//Only sets if controller struct is initialised as addon paks do.
void retro_set_controller_port_device(unsigned in_port, unsigned device) {
    if (in_port < 4){
        switch(device)
        {
            case RETRO_DEVICE_NONE:
               if (controller[in_port].control){
                   controller[in_port].control->Present = 0;
                   break;
               } else {
                   pad_present[in_port] = 0;
                   break;
               }

            case RETRO_DEVICE_JOYPAD:
            default:
               if (controller[in_port].control){
                   controller[in_port].control->Present = 1;
                   break;
               } else {
                   pad_present[in_port] = 1;
                   break;
               }
        }
    }
}

unsigned retro_api_version(void) { return RETRO_API_VERSION; }

void retro_cheat_reset(void)
{
    ITP_RESET("cheats reset");
    cheat_list_changing();
    cheat_delete_all(&g_cheat_ctx);
    /* Joey64 (2026-12-06): the ROM database's own fixes (its Cheat0 lines, e.g. Star Revenge 4.9's osViBlack) stay on
     * when the frontend resets its cheats; before, any cheat change dropped them until the next start. */
    if (ROM_PARAMS.cheats)
        cheat_add_hacks(&g_cheat_ctx, ROM_PARAMS.cheats);
}

void retro_cheat_set(unsigned index, bool enabled, const char* codeLine)
{
    ITP_RESET("cheat set");
    char name[256];
    m64p_cheat_code *mupenCode;
    int matchLength=0,partCount=0,maxParts=0;
    uint32_t *codeParts;
    int cursor;

    //Generate a name
    sprintf(name, "cheat_%u",index);

    /* Joey64: the parts and codes were fixed arrays of 256 on the stack, filled with no bound, and each part's copy
     * wrote its end mark one byte past its buffer: a code of more than 128 lines (widescreen sets, 60 fps codes)
     * overran them, "stack corruption detected" (report 421). Count the parts first, then size both on the heap. */
    for (cursor=0;;cursor++)
    {
        if (ISHEXDEC){
            matchLength++;
        } else {
            if (matchLength){
               maxParts++;
               matchLength=0;
            }
        }
        if (!codeLine[cursor]){
            break;
        }
    }
    codeParts = (uint32_t*)malloc((maxParts + 1) * sizeof(*codeParts));
    mupenCode = (m64p_cheat_code*)malloc((maxParts / 2 + 1) * sizeof(*mupenCode));
    if (!codeParts || !mupenCode){
        free(codeParts);
        free(mupenCode);
        return;
    }
    matchLength=0;

    //Break the code into Parts
    for (cursor=0;;cursor++)
    {
        if (ISHEXDEC){
            matchLength++;
        } else {
            if (matchLength){
               char *codePartS = (char*)malloc(matchLength + 1);
               if (codePartS){
                  memcpy(codePartS,codeLine+cursor-matchLength,matchLength);
                  codePartS[matchLength]=0;
                  codeParts[partCount++]=strtoul(codePartS,NULL,16);
                  free(codePartS);
               }
               matchLength=0;
            }
        }
        if (!codeLine[cursor]){
            break;
        }
    }

    //Assign the parts to mupenCode
    for (cursor=0;2*cursor+1<partCount;cursor++){
        mupenCode[cursor].address=codeParts[2*cursor];
        mupenCode[cursor].value=codeParts[2*cursor+1];
    }

    //Assign to mupenCode
    cheat_add_new(&g_cheat_ctx, name, mupenCode, partCount / 2);
    cheat_set_enabled(&g_cheat_ctx, name, enabled);
    free(codeParts);
    free(mupenCode);
}

void retro_return(void)
{
    if(!(current_rdp_type == RDP_PLUGIN_GLIDEN64 && EnableThreadedRenderer))
    {
       co_switch(retro_thread);
    }
}

uint32_t get_retro_screen_width()
{
    return retro_screen_width;
}

uint32_t get_retro_screen_height()
{
    return retro_screen_height;
}

static int GamesharkActive = 0;

int event_gameshark_active(void)
{
    return GamesharkActive;
}

void event_set_gameshark(int active)
{
    // if boolean value doesn't change then just return
    if (!active == !GamesharkActive)
        return;

    // set the button state
    GamesharkActive = (active ? 1 : 0);

    // notify front-end application that gameshark button state has changed
    StateChanged(M64CORE_INPUT_GAMESHARK, GamesharkActive);
}

/* Joey64 (host's longest-freeze line): nanoseconds spent preparing code and shaders so far, counted only where the game
 * waits for it: [0] CPU and RSP code compiled on the emulation thread, [1] pipelines built on the emulation thread, or
 * waited for there while a worker builds them, [2] the same on another thread, for a draw that needs them (never a build in
 * the background that no draw waits for). The thread that asks is
 * the emulation thread, from its first call on; what came before that is [2] or not counted. */
static uint64_t joey_prepare_ns_total[3];
static __thread int joey_prepare_reader;

void joey64_prepare_note(int shaders, uint64_t ns)
{
    if (!shaders && !joey_prepare_reader)
        return;
    __atomic_fetch_add(&joey_prepare_ns_total[!shaders ? 0 : joey_prepare_reader ? 1 : 2], ns, __ATOMIC_RELAXED);
}

__attribute__((visibility("default"))) void joey64_prepare_ns(uint64_t out[3])
{
    int i;
    joey_prepare_reader = 1;
    for (i = 0; i < 3; ++i)
        out[i] = __atomic_load_n(&joey_prepare_ns_total[i], __ATOMIC_RELAXED);
}

/* Joey64 (host freeze check): the N64 CPU as it stands between frames, read by the host on the emulation thread after
 * retro_run. out[0] the PC (where the frame's last VI event found the CPU), out[1] CP0 Status, out[2] MI_INTR,
 * out[3] MI_INTR_MASK. A game locked in a loop shows the same few PCs frame after frame; a VI interrupt left pending
 * with interrupts off says the CPU no longer takes interrupts. Returns how many values were written (at most n). */
__attribute__((visibility("default"))) int joey64_cpu_probe(uint32_t *out, int n)
{
    const uint32_t *pc;
    uint32_t v[6];
    int i, k;
    if (!out || n <= 0)
        return 0;
    pc = r4300_pc(&g_dev.r4300);
    if (!pc)
        return 0;
#ifdef NEW_DYNAREC
    if (!g_dev.r4300.cp0.new_dynarec_hot_state)
        return 0;
#endif
    v[0] = *pc;
    v[1] = r4300_cp0_regs(&g_dev.r4300.cp0)[CP0_STATUS_REG];
    v[2] = g_dev.mi.regs[MI_INTR_REG];
    v[3] = g_dev.mi.regs[MI_INTR_MASK_REG];
    v[4] = (uint32_t)r4300_regs(&g_dev.r4300)[31];                  /* the return address */
    v[5] = r4300_cp0_regs(&g_dev.r4300.cp0)[CP0_EPC_REG];
    k = n < 6 ? n : 6;
    for (i = 0; i < k; ++i)
        out[i] = v[i];
    return k;
}
