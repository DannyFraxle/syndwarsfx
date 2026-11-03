/******************************************************************************/
// Syndicate Wars Fan Expansion, source port of the classic game from Bullfrog.
/******************************************************************************/
/** @file hwrender_glue.c
 *     Host-side glue to the FX3D OpenGL hardware renderer.
 * @par Purpose:
 *     See hwrender_glue.h. The hardware renderer is always built and enabled
 *     by default in this build, so all entry points are fully functional.
 * @par  Copying and copyrights:
 *     This program is free software; you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation; either version 2 of the License, or
 *     (at your option) any later version.
 */
/******************************************************************************/
#include "hwrender_glue.h"
#include "fpv.h"

/* The hardware renderer is enabled by default. The --hwrender CLI flag is
 * retained for backward compatibility but is no longer required. */
static TbBool hwr_glue_requested = true;

/* FX3D config, with defaults (overridden by fx3d.ini [fx3d] then CLI). */
int fx3d_aa_samples = 4;
int fx3d_filter_ground = 1;
int fx3d_filter_objects = 1;
int fx3d_filter_sprites = 1;

/* Frame-rate: uncapped present rate, vsync on, FPS overlay on.
 * These match the shipped conf/fx3d.ini [fx3d] section. */
int fx3d_target_fps = 0;
int fx3d_vsync = 1;
int fx3d_show_fps = 1;
int fx3d_debug_things = 0;

int fx3d_cli_aa = -1;
int fx3d_cli_filter_ground = -1;
int fx3d_cli_filter_objects = -1;
int fx3d_cli_filter_sprites = -1;

void fx3d_config_finalize(void)
{
    /* Command line wins over rules.ini for any explicitly-set option. */
    if (fx3d_cli_aa >= 0)             fx3d_aa_samples    = fx3d_cli_aa;
    if (fx3d_cli_filter_ground >= 0)  fx3d_filter_ground = fx3d_cli_filter_ground;
    if (fx3d_cli_filter_objects >= 0) fx3d_filter_objects = fx3d_cli_filter_objects;
    if (fx3d_cli_filter_sprites >= 0) fx3d_filter_sprites = fx3d_cli_filter_sprites;

    /* Publish frame-rate settings to the game-speed layer. */
    {
        extern unsigned short target_fps;   /* game_speed.c */
        extern int show_fps_counter;        /* game_speed.c */
        if (fx3d_target_fps < 0) fx3d_target_fps = 0;
        target_fps = (unsigned short)fx3d_target_fps;
        show_fps_counter = fx3d_show_fps;
    }
    {
        extern TbBool debug_hud_things;   /* thing_debug.c */
        debug_hud_things = fx3d_debug_things ? true : false;
    }
#if defined(HAVE_HWRENDER)
    {
        /* Publish the MSAA sample count so the GL window is created with a
         * multisample pixel format. */
        extern int lbGLMultisampleSamples;
        lbGLMultisampleSamples = fx3d_aa_samples;
    }
#endif
}

#if defined(HAVE_HWRENDER)

#include "hwr_api.h"
#include "hwr_lights.h"
#include "hwr_sprite.h"
#include "hwr_tuning.h"
#include "hwr_thingbrowse.h"
#include "hwr_source_sw.h"
#include "bfscreen.h"
#include "display.h"
#include "enginpeff.h"
#include "game_options.h"
#include "game_speed.h"
#include "swlog.h"

#include <string.h>
#include <SDL.h>

/* Set in bflibrary's SDL2 screen backend so the window is created with the
 * SDL_WINDOW_OPENGL flag (required before a GL context can be made current). */
extern int lbUseOpenGLWindow;
/* The window created by the bflibrary SDL2 backend. */
extern SDL_Window *lbWindow;
/* Presentation hook called by bflibrary's swap routines while a GL window is
 * in use (covers e.g. palette fades that swap outside the main loop). */
extern void (*lbScreenSwapHook)(void);
/* The active palette as set by LbPaletteSet - the authoritative palette the
 * software path blits with (full-range 8-bit). Every screen and fade funnels
 * through it, unlike the various game-side palette arrays (display_palette,
 * anim_palette, vga_pal, ...). 256 SDL_Color entries. */
extern SDL_Color lbPaletteColors[256];

static TbBool hwr_glue_active = false;
/* User-toggled (spacebar): true forces the software renderer even though the
 * GL context stays up. Keeping the context alive avoids re-creating every
 * phase module's lazily-allocated GL objects, and LbScreenSwap() has no
 * software-surface fallback for a GL window, so presentation always goes
 * through the GL blit path regardless of this flag. */
static TbBool hwr_sw_forced = false;

/* Set by hwrender_floor_gate() when the engine view was gated for 3D this
 * frame; tells the present path to render the 3D scene and key the overlay. */
int hwr_floor_gated_frame = 0;
/* When set, forces the WScreen composite to full opacity so popup controls
 * (e.g. pause screen) stay solid while the box fill tint comes from the GL
 * overlay pass instead of alpha-blending the whole WScreen. */
static int hwr_opaque_present = 0;
/* Key index the source side discards (kept in sync with HWR_KEY_INDEX). */
extern int hwr_sw_key_index;

/* Present the current 8-bit WScreen through the GL pipeline and swap. Shared by
 * the main-loop present and the bflibrary swap hook. */
static void glue_present(void)
{
    int w = lbDisplay.GraphicsScreenWidth;
    int h = lbDisplay.GraphicsScreenHeight;
    unsigned char pal[256 * 3];
    int c;

    if (!hwr_glue_active)
        return;
    if (lbDisplay.WScreen == NULL || w <= 0 || h <= 0) {
        hwr_draw_frame();
        hwr_present();
        hwr_floor_gated_frame = 0;
        return;
    }

    for (c = 0; c < 256; c++) {
        pal[c * 3 + 0] = lbPaletteColors[c].r;
        pal[c * 3 + 1] = lbPaletteColors[c].g;
        pal[c * 3 + 2] = lbPaletteColors[c].b;
    }

    if (ingame.DisplayMode == DpM_ENGINEPLY && hwrender_active()) {
        /* In-game engine view: render the 3D scene, then composite the software
         * objects/sprites/HUD on top, discarding the key so the floor shows.
         * Driven by the display mode (not a per-frame flag) so skipped-redraw
         * frames stay consistent instead of flashing the key colour. */
        {
            HwrLightDefaults d = hwr_lights_defaults();
            int dw = 0, dh = 0;
            fpv_present_update();
            /* SSAO, the water reflections and the rain fog all take the
             * first-person camera (hwr_ssao_set_fpv, fed from the floor pass).
             * The fog's ramp is an eye distance there, so it has its own. */
            if (fpv_active) {
                d.fog_start = d.fpv_fog_start;
                d.fog_end = d.fpv_fog_end;
            }
            hwr_drawable_size(&dw, &dh);
            /* Per-level sun direction: when auto_azimuth is on, replace the ini
             * bearing with the angle derived from this level's baked SW floor
             * shading, so building shadows fall the same way the software render
             * intended (each level bakes a different direction). Falls back to
             * the ini azimuth when the baked data has no clear direction. */
            if (d.sun_auto_azimuth) {
                HwrSunHint h;
                hwr_sw_sun_hint(&h);
                /* Log once per level (on the first frame after the map changed).
                 * Always dump both fields' stats so we can see which (if any)
                 * carries the baked direction. */
                if (h.fresh && d.sun_debug) {
                    LOGERR("FX3D sun: map_null=%d floor=%ld | Ambient std=%.1f az=%.0f coh=%.2f | "
                        "Shade std=%.1f az=%.0f coh=%.2f | picked field=%d az=%.1f",
                        h.map_null, h.nfloor,
                        h.amb_std, h.amb_az, h.amb_coh,
                        h.shd_std, h.shd_az, h.shd_coh,
                        h.field, h.azimuth);
                }
                if (h.azimuth >= 0.0f)
                    d.sun_azimuth = h.azimuth;
            }
            hwr_sun_config(d.sun_enable, d.sun_bright, d.sun_ambient,
                d.sun_azimuth, d.sun_elevation, d.sun_pcf,
                d.sun_bias, d.sun_slope, d.sun_units, d.sun_debug,
                d.sun_haze);
            hwr_ssao_config(d.ssao_enable, d.ssao_max_px, d.ssao_world,
                d.ssao_strength, d.ssao_bias, d.ssao_debug);
            hwr_ssao_reflect_config(d.water_reflect_enable, d.water_reflect_strength,
                d.water_reflect_sky_r, d.water_reflect_sky_g, d.water_reflect_sky_b,
                d.water_reflect_debug, d.water_reflect_blur);
            hwr_transparent_config(d.transp_enable, d.transp_alpha,
                deep_radar_surface_col);
            hwr_sprites_trans_config(d.transp_sprite_enable, d.transp_sprite_alpha);
            bullettime_config(d.bullettime_enable, d.bullettime_scale,
                d.bullettime_hold_ms, d.bullettime_ramp_ms,
                d.bullettime_min_intensity, d.bullettime_range_tiles);
            hwr_bullettime_config(d.bullettime_enable, d.bullettime_blur_strength,
                d.bullettime_trail);
            hwr_thingno_debug(d.thingno_debug);
            hwr_sprites_debug(d.sprite_debug);
            hwr_scene_begin();
            hwr_sun_shadow_pass();           /* depth from sun -> shadow map */
            hwr_ssao_begin(dw, dh);          /* binds the G-buffer (or back buffer) */
            hwr_floor_render(pal, fx3d_filter_ground);
            hwr_shadows_render();
            hwr_faces_render(pal, fx3d_filter_objects);
            hwr_reflect_render(pal);          /* chameleon vehicle paint */
            hwr_sprites_render(pal, fx3d_filter_sprites);
            hwr_transparent_render(pal, fx3d_filter_objects);  /* blended faces (Phase 8) */
            hwr_sprites_trans_render(pal, fx3d_filter_sprites); /* blended sprites (Phase 8) */
            hwr_ssao_resolve();              /* composites colour*AO to back buffer */
            {
                /* AntiAliasing only does anything if the G-buffer itself came
                 * up multisampled - the back buffer's MSAA never sees the
                 * scene while SSAO/reflections are on. Report once, and only
                 * when the request was silently dropped, so a config that
                 * looks enabled but renders aliased says why. */
                static TbBool msaa_logged = false;
                if (!msaa_logged) {
                    int c = 0, mx = 0, tmx = 0, want = 0, got = 0;
                    unsigned st = 0;
                    hwr_ssao_msaa_info(&c, &mx, &tmx, &want, &got, &st);
                    if (c >= 2 && got < 2) {
                        LOGERR("FX3D MSAA: AntiAliasing=%d requested but the"
                            " G-buffer is single-sample (max=%d texmax=%d"
                            " want=%d fbo=0x%04x gbuf %dx%d)", c, mx, tmx,
                            want, st, dw, dh);
                    }
                    msaa_logged = true;
                }
            }
            hwr_ssao_blit_depth();           /* scene depth -> back buffer for beams */
            if (fpv_active) {
                /* What is under the crosshair, for the game's targeting.
                 * Prefer the G-buffer world position: the depth buffer holds
                 * the floor pushed back by [fpv] floor_bias, so unprojecting
                 * it would aim beyond the real ground point. */
                float wp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                if (hwr_ssao_read_world_pos(0.5f, 0.5f, wp)) {
                    if (wp[0] != 0.0f || wp[1] != 0.0f || wp[2] != 0.0f)
                        fpv_set_centre_world(wp);
                    else
                        fpv_set_centre_depth(1.0f, 0);   /* sky */
                } else {
                    float dep = 1.0f;
                    int ok = hwr_fpv_centre_depth(&dep);
                    fpv_set_centre_depth(dep, ok);
                }
            }
            hwr_beams_render();              /* depth-tested weapon beams (zap/laser) */
            hwr_overlay_render();            /* screen-space tinted overlays (shield/blast) */
            {
                /* Procedural rain: real alpha-blended GL overlay, only while it's
                 * actually raining (engine_hwr_suppress_rain gates the old SW
                 * pixel-block draw off whenever hwrender is active, regardless
                 * of weather, so this is the only rain path in that case). */
                int raining = (gamep_scene_effect_type == ScEff_RAIN);
                /* Weather haze first, so the rain streaks stay crisp in front
                 * of the fog rather than being greyed out by it. */
                hwr_fog_config(raining && d.fog_enable, d.fog_r, d.fog_g,
                    d.fog_b, d.fog_density, d.fog_start, d.fog_end,
                    d.fog_scr_start, d.fog_scr_end);
                hwr_fog_render();
                hwr_rain_config(raining && d.rain_enable, d.rain_alpha,
                    d.rain_density, d.rain_speed, d.rain_width, d.rain_length,
                    d.rain_angle * 0.0174533f);
                hwr_rain_render();
            }
            hwr_bullettime_render(bullettime_intensity());
            hwr_thingno_render();            /* overlay ThingNo debug labels */
            hwr_sprites_debug_render();      /* overlay sprite debug labels */
            hwr_thingbrowse_render();        /* thing category browser (F5) */
            hwr_tuning_render();             /* lighting tuning panel (F7) */
        }
        /* Transparent HUD option (PanelPermutation == -1): blend the keyed HUD
         * overlay over the 3D scene. The software path's own transparency
         * blends against the engine framebuffer, which here is just the key, so
         * it can't see the 3D — do the blend at composite time instead. */
        /* PanelPermutation == -1: luma-split composite — dark pixels (panel
         * background fill) blended at 0.5 alpha, bright pixels (outlines,
         * numbers, powerbar, map) fully opaque. bg_luma threshold 0.18 sits
         * between the dark purple fill (luma ~0.03) and bright cyan outlines
         * (luma ~0.6); adjust in fx3d.ini if needed.
         * Exception: hwr_opaque_present (pause popup) forces full opacity. */
        if (ingame.PanelPermutation == -1 && !hwr_opaque_present) {
            hwr_present_indexed_keyed_luma((const unsigned char *)lbDisplay.WScreen,
                w, h, w, pal, HWR_KEY_INDEX, 0.5f, 0.38f);
        } else {
            hwr_present_indexed_keyed((const unsigned char *)lbDisplay.WScreen,
                w, h, w, pal, HWR_KEY_INDEX);
        }
    } else {
        fpv_disable();
        /* Menus / non-engine screens: plain full blit. */
        hwr_present_indexed((const unsigned char *)lbDisplay.WScreen, w, h, w,
            pal);
    }
    hwr_present();
    hwr_floor_gated_frame = 0;
}

/* Declarations from libswrender for the sprite-suppression gate. */
extern int engine_hwr_suppress_sprites;
/* Declaration from libswrender for the SW rain-suppression gate. */
extern int engine_hwr_suppress_rain;
/* Declaration from libswrender for the first-person SW draw gate. */
extern int engine_hwr_fpv;
/* Target-box list (hud_target.c); cleared per frame, refilled during HUD draw,
 * consumed by the GL overlay pass. */
extern int hwr_tgtbox_count;
/* Pause popup box fills (fepause.c); consumed by the GL overlay pass. */
extern int hwr_pause_box_count;

void hwrender_explode_captured(void)
{
    if (!hwrender_active())
        return;
    hwr_sw_capture_explode();
}

TbBool hwrender_floor_gate(void)
{
    int w, h;
    /* Reset the sprite-suppression gate; only set it below if we collect. */
    engine_hwr_suppress_sprites = 0;
    /* Reset the rain-suppression gate; only set it below when active, so the
     * SW pixel-block rain still draws normally in a pure software build. */
    engine_hwr_suppress_rain = 0;
    hwr_tgtbox_count = 0;
    hwr_pause_box_count = 0;
    engine_hwr_fpv = 0;
    if (!hwrender_active())
        return false;
    w = lbDisplay.GraphicsScreenWidth;
    h = lbDisplay.GraphicsScreenHeight;
    /* Snapshot the engine camera now, while the projection globals are valid for
     * the floor (later BAT/billboard sub-renders overwrite them). */
    hwr_sw_capture();
    fpv_capture_turn();
    engine_hwr_fpv = fpv_active;
    if (lbDisplay.WScreen != NULL && w > 0 && h > 0) {
        /* Fill the engine framebuffer with the key; SW objects/sprites/HUD draw
         * over it, the 3D floor shows through it at present time. */
        memset(lbDisplay.WScreen, HWR_KEY_INDEX, (size_t)w * h);
    }
    /* Collect Thing-based sprites for HW billboard rendering, set the
     * suppress-sprites gate so the SW drawlist exec skips them. */
    hwr_sw_collect_sprites();
    engine_hwr_suppress_sprites = 1;
    /* The FX3D GL rain overlay (hwr_rain_render) replaces the SW pixel-block
     * rain draw so it can genuinely alpha-blend over the 3D scene. */
    engine_hwr_suppress_rain = 1;
    hwr_floor_gated_frame = 1;
    return true;
}

void hwrender_set_requested(TbBool on)
{
    hwr_glue_requested = on;
    /* Request a GL-capable window now, before the video mode is set up. */
    lbUseOpenGLWindow = on ? 1 : 0;
    if (on) {
        /* A click that brings the window into focus should also be delivered to
         * the game, so the first click after launch isn't silently swallowed. */
        SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    }
}

TbBool hwrender_requested(void)
{
    return hwr_glue_requested;
}

TbBool hwrender_active(void)
{
    return hwr_glue_active && !hwr_sw_forced;
}

TbBool hwrender_startup(int view_w, int view_h)
{
    if (!hwr_glue_requested || hwr_glue_active)
        return hwr_glue_active;
    if (lbWindow == NULL) {
        LOGERR("FX3D: no SDL window to attach a GL context to");
        return false;
    }
    {
        HwrConfig cfg;
        cfg.aa_samples     = fx3d_aa_samples;
        cfg.filter_ground  = fx3d_filter_ground;
        cfg.filter_objects = fx3d_filter_objects;
        cfg.filter_sprites = fx3d_filter_sprites;
        cfg.vsync          = fx3d_vsync;
        hwr_set_config(&cfg);
    }
    if (hwr_init(lbWindow) != HWR_OK) {
        LOGERR("FX3D: hardware renderer init failed: %s", hwr_last_error());
        return false;
    }
    hwr_set_source(hwr_sw_source(view_w, view_h));
    hwr_sw_key_index = HWR_KEY_INDEX;
    lbScreenSwapHook = glue_present;
    hwr_glue_active = true;
    /* Make sure the GL window is shown, raised and holds input focus from the
     * start; otherwise (e.g. launched from a terminal that keeps foreground
     * focus) the first click is consumed just focusing the window, and input
     * stays stale until the user alt-tabs. */
    SDL_ShowWindow(lbWindow);
    SDL_RaiseWindow(lbWindow);
    SDL_SetWindowInputFocus(lbWindow);
    SDL_PumpEvents();
    LOGSYNC("FX3D: hardware renderer active (%dx%d)", view_w, view_h);
    return true;
}

TbBool hwrender_present_frame(void)
{
    if (!hwr_glue_active)
        return false;
    /* WScreen is a persistent app-owned 8-bit buffer (allocated via the engine
     * memory table as *W_SCREEN), tightly packed at GraphicsScreenWidth and
     * valid regardless of surface lock state in this build. */
    glue_present();
    return true;
}

void hwrender_shutdown(void)
{
    if (hwr_glue_active) {
        lbScreenSwapHook = NULL;
        hwr_shutdown();
        hwr_glue_active = false;
    }
}

/* Whether entering forced-SW mode dropped the game to its "low resolution"
 * mode; set only when we made that switch ourselves, so returning to HW
 * restores high resolution only if we're the ones who left it. */
static TbBool hwr_sw_res_forced = false;

/* game.c: reloads/rescales the HUD panel sprites, mouse pointer sprites and
 * small font for whatever screen mode is now active. setup_screen_mode()
 * alone resizes the window/buffers but leaves those cached at the old
 * resolution's scale - this is the other half of the same built-in
 * resolution-switcher screen_mode_switch_to_next() (bound to F8) uses. */
extern TbBool adjust_mission_engine_to_video_mode(void);

void hwrender_toggle(void)
{
    if (!hwr_glue_active)
        return;
    hwr_sw_forced = !hwr_sw_forced;

    if (hwr_sw_forced) {
        /* Entering forced-SW mode: the software rasterizer's fixed-size
         * buffers and sprite-scaling code are only built/tested against the
         * game's "low resolution" mode. Route the switch through the same
         * runtime resolution-switcher the options menu's High Resolution
         * toggle (and the F8 debug key) uses rather than patching individual
         * lbDisplay fields by hand; that keeps every dependent piece of
         * state (window size, GraphicsWindow*, mouse scale, HUD layout,
         * vec tables, panel/pointer/font sprite scale) consistent in the
         * same two already-proven calls. */
        if (game_high_resolution) {
            game_high_resolution = false;
            setup_screen_mode(screen_mode_game_lo);
            adjust_mission_engine_to_video_mode();
            hwr_sw_res_forced = true;
        }
        LOGSYNC("FX3D: software renderer active");
    } else {
        if (hwr_sw_res_forced) {
            game_high_resolution = true;
            setup_screen_mode(screen_mode_game_hi);
            adjust_mission_engine_to_video_mode();
            hwr_sw_res_forced = false;
        }
        LOGSYNC("FX3D: hardware renderer active");
    }
}

void hwrender_set_opaque_present(int on)
{
#if defined(HAVE_HWRENDER)
    hwr_opaque_present = on;
#else
    (void)on;
#endif
}

#endif /* HAVE_HWRENDER */
