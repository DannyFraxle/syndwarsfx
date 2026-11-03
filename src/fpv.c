/******************************************************************************/
// Syndicate Wars Fan Expansion, source port of the classic game from Bullfrog.
/******************************************************************************/
/** @file fpv.c
 *     FX3D first-person view.
 * @par Purpose:
 *     See fpv.h.
 * @par Comment:
 *     The software engine keeps running its normal isometric camera
 *     underneath: it still builds the draw list the GL renderer reads, and it
 *     still does all of the mouse picking. This module only steers it. The
 *     hidden camera is turned to the view yaw, so the keyboard control's
 *     camera-relative directions (local_to_worldr) become forward / back /
 *     strafe; it is pushed a few tiles ahead of the agent, so its draw list
 *     covers what is in front of us rather than behind; and the game's mouse
 *     position is placed on the isometric projection of the world point under
 *     the crosshair, which the renderer reads back from the depth buffer. The
 *     existing picks (people, items, vehicles, faces, ground) then work
 *     unchanged.
 * @par  Copying and copyrights:
 *     This program is free software; you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation; either version 2 of the License, or
 *     (at your option) any later version.
 */
/******************************************************************************/
#include "fpv.h"

#include "bfscreen.h"

int fpv_active = 0;
int fpv_hidden_thing = 0;
/* 0..1 strength of the red "you were hit" screen tint (read by the renderer). */
float fpv_hit_flash = 0.0f;

#if defined(HAVE_HWRENDER)

#include <math.h>
#include <SDL.h>

#include "bfline.h"
#include "bfpixel.h"
#include "bfscreen.h"
#include "engincam.h"
#include "engincolour.h"
#include "engintrns.h"

#include "bigmap.h"
#include "game.h"
#include "game_options.h"
#include "game_speed.h"
#include "hwrender_glue.h"
#include "hwr_lights.h"
#include "player.h"
#include "plyr_usrinp.h"
#include "thing.h"

/* Engine angle units: 2048 steps per circle, engn_cam_yaw holds them << 5. */
#define FPV_RAD_PER_YAW_UNIT (6.28318531f / (2048.0f * 32.0f))
#define FPV_DEG2RAD          (3.14159265f / 180.0f)
/* Must match the near plane in hwr_fpv_build() (source_sw.c). */
#define FPV_ZNEAR            8.0f
#define FPV_PITCH_LIMIT      1.40f
/* Aim point when nothing is drawn under the crosshair (sky). */
#define FPV_SKY_AIM_DIST     4096.0f

/* Hit flash: the target jumps up by the damage taken and fades out; the shown
 * value eases toward it so the tint comes in smoothly rather than popping. */
static float hit_target = 0.0f;
static short hit_last_health = 0;
static ThingIdx hit_last_thing = 0;
static Uint32 hit_last_tick = 0;

static float fpv_yaw;       /* radians; forward = (sin, cos) in world x/z */
static float fpv_pitch;     /* radians; positive looks up */
static s32 fpv_yaw_written;
static TbBool fpv_yaw_written_valid = false;

static float eye_prev[3], eye_cur[3];
static TbBool eye_valid = false;
static short eye_thing = 0;

/* The view actually handed to the renderer last, so the depth read back for
 * that frame unprojects with the camera that drew it. */
static float last_eye[3], last_yaw, last_pitch;
static TbBool last_view_valid = false;

static float hit[3];
static TbBool hit_valid = false;
static short pick_x, pick_y;
static TbBool pick_valid = false;

static void fpv_update_hit_flash(void)
{
    struct Thing *p_person;
    ThingIdx dcthing;
    Uint32 now;
    float dt;

    now = SDL_GetTicks();
    dt = (hit_last_tick != 0) ? (float)(now - hit_last_tick) : 0.0f;
    if (dt > 250.0f)
        dt = 250.0f;
    hit_last_tick = now;

    dcthing = players[local_player_no].DirectControl[0];
    if (dcthing > 0) {
        p_person = &things[dcthing];
        if ((dcthing == hit_last_thing) && (p_person->Health < hit_last_health)) {
            float maxh, amt;
            maxh = (p_person->U.UPerson.MaxHealth > 0) ? (float)p_person->U.UPerson.MaxHealth : 1.0f;
            amt = 4.0f * (float)(hit_last_health - p_person->Health) / maxh;
            if (amt > 1.0f) amt = 1.0f;
            amt = 0.45f + 0.55f * amt;
            if (amt > hit_target)
                hit_target = amt;
        }
        hit_last_health = p_person->Health;
    }
    hit_last_thing = dcthing;

    hit_target -= dt / 550.0f;
    if (hit_target < 0.0f)
        hit_target = 0.0f;
    fpv_hit_flash += (hit_target - fpv_hit_flash) * ((dt < 60.0f) ? dt / 60.0f : 1.0f);
    if (fpv_hit_flash < 0.002f)
        fpv_hit_flash = 0.0f;
}

static void fpv_forward(float yaw, float pitch, float out[3])
{
    out[0] = sinf(yaw) * cosf(pitch);
    out[1] = sinf(pitch);
    out[2] = cosf(yaw) * cosf(pitch);
}

static ushort fpv_saved_ctlmode = UInpCtr_Mouse;
static TbBool fpv_mouse_held = false;
static TbBool fpv_rel_mouse = false;

/******************************************************************************/

static struct Thing *fpv_view_thing(void)
{
    struct Thing *p_person;
    ThingIdx dcthing;

    dcthing = players[local_player_no].DirectControl[0];
    if (dcthing <= 0)
        return NULL;
    p_person = &things[dcthing];
    if (((p_person->Flag & TngF_InVehicle) != 0) && (p_person->U.UPerson.Vehicle > 0))
        return &things[p_person->U.UPerson.Vehicle];
    return p_person;
}

static void fpv_set_control_mode(ushort ctlmode)
{
    PlayerInfo *p_locplayer;
    struct SpecialUserInput *p_usrinp;

    p_locplayer = &players[local_player_no];
    p_usrinp = &p_locplayer->UserInput[0];
    p_usrinp->ControlMode &= UInpCtr_AllFlagsMask;
    p_usrinp->ControlMode |= ctlmode;
    p_locplayer->State[0] = 0;
}

static void fpv_update_rel_mouse(void)
{
    TbBool want;

    want = fpv_active && !fpv_mouse_held;
    if (want == fpv_rel_mouse)
        return;
    SDL_SetRelativeMouseMode(want ? SDL_TRUE : SDL_FALSE);
    if (want) {
        /* Drop whatever motion piled up while the mouse was free. */
        int dx, dy;
        SDL_GetRelativeMouseState(&dx, &dy);
    }
    fpv_rel_mouse = want;
}

/* The game can still turn the camera itself (rotate keys, track_angle); fold
 * any change made since we last wrote it into the view yaw, so those keys turn
 * the first-person view as well. */
static void fpv_adopt_engine_yaw(void)
{
    if (fpv_yaw_written_valid && (engn_cam_yaw != fpv_yaw_written))
        fpv_yaw += (float)(engn_cam_yaw - fpv_yaw_written) * FPV_RAD_PER_YAW_UNIT;
}

static void fpv_write_engine_yaw(void)
{
    const float full = 6.28318531f;

    fpv_yaw = fmodf(fpv_yaw, full);
    if (fpv_yaw < 0.0f)
        fpv_yaw += full;
    engn_cam_yaw = (s32)(fpv_yaw / FPV_RAD_PER_YAW_UNIT);
    fpv_yaw_written = engn_cam_yaw;
    fpv_yaw_written_valid = true;
}


/******************************************************************************/

void fpv_toggle(void)
{
    if (fpv_active) {
        fpv_disable();
        return;
    }
    if (!hwrender_active() || (ingame.DisplayMode != DpM_ENGINEPLY))
        return;
    /* Keyboard control is per local user; keep to the plain one-user case. */
    if (in_network_game || players[local_player_no].DoubleMode)
        return;
    if (fpv_view_thing() == NULL)
        return;

    fpv_active = 1;
    fpv_yaw = (float)engn_cam_yaw * FPV_RAD_PER_YAW_UNIT;
    fpv_pitch = -0.12f;
    fpv_yaw_written_valid = false;
    eye_valid = false;
    last_view_valid = false;
    hit_valid = false;
    pick_valid = false;
    fpv_saved_ctlmode = user_input_control_mode_get(local_player_no, 0);
    fpv_set_control_mode(UInpCtr_Keyboard);
    fpv_update_rel_mouse();
}

void fpv_disable(void)
{
    if (!fpv_active)
        return;
    fpv_active = 0;
    fpv_hidden_thing = 0;
    fpv_hit_flash = 0.0f;
    hit_target = 0.0f;
    hit_last_thing = 0;
    eye_valid = false;
    last_view_valid = false;
    hit_valid = false;
    pick_valid = false;
    if (fpv_saved_ctlmode != UInpCtr_Keyboard)
        fpv_set_control_mode(fpv_saved_ctlmode);
    fpv_update_rel_mouse();
}

void fpv_set_mouse_held(TbBool held)
{
    fpv_mouse_held = held;
    fpv_update_rel_mouse();
}

void fpv_present_update(void)
{
    HwrLightDefaults d;
    float sens;
    int dx, dy;

    if (!fpv_active)
        return;
    if ((ingame.DisplayMode != DpM_ENGINEPLY) || !hwrender_active()) {
        fpv_disable();
        return;
    }
    fpv_update_rel_mouse();
    fpv_update_hit_flash();
    if (!fpv_rel_mouse)
        return;

    d = hwr_lights_defaults();
    sens = d.fpv_sensitivity * FPV_DEG2RAD;
    dx = dy = 0;
    SDL_GetRelativeMouseState(&dx, &dy);

    fpv_adopt_engine_yaw();
    fpv_yaw += (float)dx * sens;
    fpv_pitch += (float)(d.fpv_invert_y ? dy : -dy) * sens;
    if (fpv_pitch > FPV_PITCH_LIMIT)
        fpv_pitch = FPV_PITCH_LIMIT;
    if (fpv_pitch < -FPV_PITCH_LIMIT)
        fpv_pitch = -FPV_PITCH_LIMIT;
    fpv_write_engine_yaw();
}

void fpv_capture_turn(void)
{
    struct Thing *p_thing;
    float pos[3];
    int i;

    if (!fpv_active) {
        fpv_hidden_thing = 0;
        return;
    }
    p_thing = fpv_view_thing();
    if (p_thing == NULL)
        return;
    fpv_hidden_thing = players[local_player_no].DirectControl[0];

    /* Same Thing -> world mapping the sprite billboards use. */
    pos[0] = (float)(p_thing->X >> 8);
    pos[1] = (float)(p_thing->Y >> 5) + hwr_lights_defaults().fpv_eye_height;
    pos[2] = (float)(p_thing->Z >> 8);

    if (eye_valid && (p_thing->ThingOffset == eye_thing)) {
        float ddx, ddz;
        ddx = pos[0] - eye_cur[0];
        ddz = pos[2] - eye_cur[2];
        /* Teleport guard, same 512 threshold as the sprite interpolation. */
        if (ddx * ddx + ddz * ddz > 512.0f * 512.0f) {
            for (i = 0; i < 3; i++)
                eye_prev[i] = pos[i];
        } else {
            for (i = 0; i < 3; i++)
                eye_prev[i] = eye_cur[i];
        }
    } else {
        for (i = 0; i < 3; i++)
            eye_prev[i] = pos[i];
    }
    for (i = 0; i < 3; i++)
        eye_cur[i] = pos[i];
    eye_thing = p_thing->ThingOffset;
    eye_valid = true;
}

int fpv_get_view(float eye[3], float *yaw, float *pitch, float *fov_deg)
{
    float a;
    int i;

    if (!fpv_active || !eye_valid)
        return 0;
    a = g_interp_alpha;
    if (a < 0.0f) a = 0.0f;
    if (a > 1.0f) a = 1.0f;
    for (i = 0; i < 3; i++)
        eye[i] = eye_prev[i] + (eye_cur[i] - eye_prev[i]) * a;
    *yaw = fpv_yaw;
    *pitch = fpv_pitch;
    *fov_deg = hwr_lights_defaults().fpv_fov;

    for (i = 0; i < 3; i++)
        last_eye[i] = eye[i];
    last_yaw = fpv_yaw;
    last_pitch = fpv_pitch;
    last_view_valid = true;
    return 1;
}

void fpv_set_centre_depth(float depth01, int valid)
{
    float fwd[3], dist;
    int i;

    if (!fpv_active || !last_view_valid) {
        hit_valid = false;
        return;
    }
    fpv_forward(last_yaw, last_pitch, fwd);
    if (valid && (depth01 < 0.99999f)) {
        /* Undo the perspective depth: the centre pixel's ray is the view
         * forward axis, so its eye-space depth is the distance along it. */
        float zfar, zn;
        zfar = hwr_lights_defaults().fpv_far;
        zn = 2.0f * depth01 - 1.0f;
        dist = 2.0f * zfar * FPV_ZNEAR / ((zfar + FPV_ZNEAR) - zn * (zfar - FPV_ZNEAR));
    } else {
        dist = FPV_SKY_AIM_DIST;
    }
    for (i = 0; i < 3; i++)
        hit[i] = last_eye[i] + fwd[i] * dist;
    hit_valid = true;
}

void fpv_set_centre_world(const float pos[3])
{
    int i;

    if (!fpv_active) {
        hit_valid = false;
        return;
    }
    for (i = 0; i < 3; i++)
        hit[i] = pos[i];
    hit_valid = true;
}

void fpv_prepare_engine_view(void)
{
    struct Thing *p_thing;
    float fwd;
    s32 cor_x, cor_z;

    if (!fpv_active)
        return;
    p_thing = fpv_view_thing();
    if (p_thing == NULL)
        return;

    fpv_adopt_engine_yaw();
    fpv_write_engine_yaw();

    fwd = hwr_lights_defaults().fpv_forward_tiles * 256.0f;
    cor_x = (p_thing->X >> 8) + (s32)(sinf(fpv_yaw) * fwd);
    cor_z = (p_thing->Z >> 8) + (s32)(cosf(fpv_yaw) * fwd);
    if (cor_x < 0) cor_x = 0;
    if (cor_x > MAP_COORD_WIDTH - 1) cor_x = MAP_COORD_WIDTH - 1;
    if (cor_z < 0) cor_z = 0;
    if (cor_z > MAP_COORD_HEIGHT - 1) cor_z = MAP_COORD_HEIGHT - 1;
    engn_xc = cor_x;
    engn_zc = cor_z;
    transform_reinit_camera();

    pick_valid = false;
    if (hit_valid) {
        struct ShEnginePoint sp;
        transform_shpoint(&sp, (int)hit[0] - engn_xc,
          (int)hit[1] - 8 * engn_yc, (int)hit[2] - engn_zc);
        pick_x = sp.X;
        pick_y = sp.Y;
        pick_valid = true;
        fpv_apply_mouse();
    }
}

void fpv_after_mouse_on_map(void)
{
    int map_x, map_z;

    if (!fpv_active || !hit_valid)
        return;
    map_x = (int)hit[0];
    map_z = (int)hit[2];
    if ((map_x <= 0) || (map_x >= MAP_COORD_WIDTH) ||
      (map_z <= 0) || (map_z >= MAP_COORD_HEIGHT))
        return;
    mouse_map_x = map_x;
    mouse_map_z = map_z;
    mouse_map_y = alt_at_point(map_x, map_z) >> 8;
}

void fpv_apply_mouse(void)
{
    if (!fpv_active || !pick_valid)
        return;
    lbDisplay.MMouseX = pick_x;
    lbDisplay.MMouseY = pick_y;
}

void fpv_swap_mouse_buttons(void)
{
    long tmp;

    tmp = lbDisplay.LeftButton;
    lbDisplay.LeftButton = lbDisplay.RightButton;
    lbDisplay.RightButton = tmp;
    tmp = lbDisplay.MLeftButton;
    lbDisplay.MLeftButton = lbDisplay.MRightButton;
    lbDisplay.MRightButton = tmp;
}

int fpv_aim_map_y(int def)
{
    /* World height is 8x map Y (same as the floor's 8*alt). */
    if (!fpv_active || !hit_valid)
        return def;
    return (int)(hit[1] / 8.0f);
}

TbBool fpv_fire_button_held(void)
{
    if (fpv_active)
        return lbDisplay.MLeftButton != 0;
    return lbDisplay.MRightButton != 0;
}

void fpv_draw_crosshair(void)
{
    PlayerInfo *p_locplayer;
    TbPixel col;
    long cx, cy, arm, gap;

    if (!fpv_active)
        return;
    p_locplayer = &players[local_player_no];
    if (p_locplayer->Target > 0)
        col = colour_lookup[ColLU_RED];
    else if (p_locplayer->Target < 0)
        col = colour_lookup[ColLU_YELLOW];
    else
        col = colour_lookup[ColLU_WHITE];

    cx = lbDisplay.GraphicsScreenWidth / 2;
    cy = lbDisplay.GraphicsScreenHeight / 2;
    arm = lbDisplay.GraphicsScreenHeight / 80;
    if (arm < 3)
        arm = 3;
    gap = arm / 2 + 1;
    LbDrawHVLine(cx - gap - arm, cy, cx - gap, cy, col);
    LbDrawHVLine(cx + gap, cy, cx + gap + arm, cy, col);
    LbDrawHVLine(cx, cy - gap - arm, cx, cy - gap, col);
    LbDrawHVLine(cx, cy + gap, cx, cy + gap + arm, col);
    LbDrawPixel(cx, cy, col);
}

#else /* !HAVE_HWRENDER */

void fpv_toggle(void) {}
void fpv_disable(void) {}
void fpv_set_mouse_held(TbBool held) { (void)held; }
void fpv_present_update(void) {}
void fpv_capture_turn(void) {}
void fpv_prepare_engine_view(void) {}
void fpv_after_mouse_on_map(void) {}
void fpv_apply_mouse(void) {}
void fpv_draw_crosshair(void) {}
void fpv_set_centre_depth(float depth01, int valid) { (void)depth01; (void)valid; }
void fpv_set_centre_world(const float pos[3]) { (void)pos; }
void fpv_swap_mouse_buttons(void) {}
int fpv_aim_map_y(int def) { return def; }
TbBool fpv_fire_button_held(void) { return lbDisplay.MRightButton != 0; }
int fpv_get_view(float eye[3], float *yaw, float *pitch, float *fov_deg)
{
    (void)eye; (void)yaw; (void)pitch; (void)fov_deg;
    return 0;
}

#endif /* HAVE_HWRENDER */
/******************************************************************************/
