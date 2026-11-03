/******************************************************************************/
// Syndicate Wars Fan Expansion, source port of the classic game from Bullfrog.
/******************************************************************************/
/** @file fpv.h
 *     FX3D first-person view.
 * @par Purpose:
 *     Looks through the controlled agent's eyes in the FX3D renderer: the GL
 *     camera snaps to the agent's head, the mouse turns the view, the game's
 *     own keyboard control moves the agent relative to it, and a crosshair at
 *     screen centre drives the existing mouse targeting.
 * @par  Copying and copyrights:
 *     This program is free software; you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation; either version 2 of the License, or
 *     (at your option) any later version.
 */
/******************************************************************************/
#ifndef FPV_H
#define FPV_H

#include "bftypes.h"

#ifdef __cplusplus
extern "C" {
#endif
/******************************************************************************/

/** Nonzero while the first-person view is on. */
extern int fpv_active;
/** The agent we look out of (0 when off); the renderer leaves its sprite out. */
extern int fpv_hidden_thing;

/** Switch the first-person view on or off (F12 in the engine view). */
void fpv_toggle(void);

/** Leave the first-person view, restoring the control mode and the mouse. */
void fpv_disable(void);

/** Release the captured mouse while a popup (pause screen) needs it. */
void fpv_set_mouse_held(TbBool held);

/** Once per GL present in the engine view: mouse look. */
void fpv_present_update(void);

/** Once per software engine frame (the FX3D floor gate): snapshot the eye. */
void fpv_capture_turn(void);

/** In show_game_engine() before the draw list is built: turn and place the
 *  hidden software camera, and put the game's mouse position on the
 *  isometric projection of whatever is under the crosshair. */
void fpv_prepare_engine_view(void);

/** After prepare_mouse_on_map(): replace the isometric ground estimate with
 *  the real point under the crosshair. */
void fpv_after_mouse_on_map(void);

/** Re-apply the crosshair mouse position (the SDL event pump overwrites it). */
void fpv_apply_mouse(void);

/** Swap the left/right mouse button state (pressed and held), so that in the
 *  first-person view the game's mouse handling sees the left button as its
 *  fire button. Called in pairs around process_mouse_inputs(). */
void fpv_swap_mouse_buttons(void);

/** Height (map Y units) to shoot at: the point under the crosshair while the
 *  first-person view is on, otherwise def (the ground-plus-margin default). */
int fpv_aim_map_y(int def);

/** The button held for continuous fire: left in first-person, else right. */
TbBool fpv_fire_button_held(void);

/** Draw the crosshair into the software HUD layer. */
void fpv_draw_crosshair(void);

/** Depth-buffer value (0..1) under the screen centre of the frame just drawn. */
void fpv_set_centre_depth(float depth01, int valid);

/** World point under the screen centre of the frame just drawn (from the
 *  G-buffer, so exact even where the floor is depth-biased). */
void fpv_set_centre_world(const float pos[3]);

/** View for the renderer: returns nonzero while active and fills the
 *  interpolated eye position, yaw/pitch (radians) and vertical FOV (degrees). */
int fpv_get_view(float eye[3], float *yaw, float *pitch, float *fov_deg);

/******************************************************************************/
#ifdef __cplusplus
}
#endif
#endif
