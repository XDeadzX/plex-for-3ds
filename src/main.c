/**
 * main.c - Plex 3DS entry point
 *
 * Init 3DS services, restore the saved Plex session, then run the
 * input -> update -> render loop until START or the HOME menu closes us.
 */

#include <3ds.h>
#include <citro2d.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#include "api/plex.h"
#include "ui/ui.h"
#include "video/video_player.h"
#include "util/config.h"
#include "util/log.h"

/* The 3dsx default main-thread stack is only 32 KB; item lists are ~31 KB
 * each and URL buffers are 3 KB, so give the main thread real headroom. */
u32 __stacksize__ = 256 * 1024;

app_config_t g_config;             /* shared with ui.c */
static px_session_t s_session;
static u32 *s_soc_buf;

static void init_services(void)
{
    gfxInitDefault();
    gfxSet3D(false);

    /* New 3DS: run the app on the faster clock (804 MHz) and L2 cache */
    osSetSpeedupEnable(true);

    s_soc_buf = (u32 *)memalign(0x1000, 0x100000);
    socInit(s_soc_buf, 0x100000);

    ndspInit();
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);

    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(C2D_DEFAULT_MAX_OBJECTS);
    C2D_Prepare();
}

static void cleanup_services(void)
{
    C2D_Fini();
    C3D_Fini();
    ndspExit();
    socExit();
    free(s_soc_buf);
    gfxExit();
}

/* Settings > Old 3DS mode: make a New 3DS behave like the original model
 * (268 MHz, no L2 cache, CPU video decoding) to test the Old 3DS path. */
void apply_old3ds_mode(bool on)
{
    bool is_new = false;
    APT_CheckNew3DS(&is_new);
    if (is_new) osSetSpeedupEnable(!on);
    video_player_set_force_software(on);
    log_write("Old 3DS mode %s%s", on ? "ON" : "off",
              (on && is_new) ? " (268 MHz, L2 off, software video)" : "");
}

int main(int argc, char *argv[])
{
    (void)argc; (void)argv;
    init_services();
    log_init();
    log_write("plex-3ds v" APP_VERSION " starting");

    srand((unsigned)svcGetSystemTick());
    config_load(&g_config);
    log_write("startup: config loaded");
    config_ensure_client_id(&g_config);
    config_to_session(&g_config, &s_session);
    log_write("startup: client id ready");

    if (!px_init() || !ui_init()) {
        log_write("init failed");
        cleanup_services();
        return 1;
    }
    log_write("startup: network and UI ready");
    video_player_init(); /* fails gracefully on Old 3DS */
    video_player_is_supported(); /* probe the hardware decoder once, logs result */
    apply_old3ds_mode(g_config.old3ds_mode);

    ui_start(&s_session);

    while (aptMainLoop()) {
        hidScanInput();
        u32 kdown = hidKeysDown();
        u32 kheld = hidKeysHeld();
        touchPosition touch;
        hidTouchRead(&touch);

        if (kdown & KEY_START) break;

        ui_update(&s_session, kdown, kheld, touch);
        ui_render(&s_session);
    }

    ui_shutdown_playback(&s_session);
    config_from_session(&g_config, &s_session);
    config_save(&g_config);

    video_player_cleanup();
    ui_cleanup();
    px_cleanup();
    log_close();
    cleanup_services();
    return 0;
}
