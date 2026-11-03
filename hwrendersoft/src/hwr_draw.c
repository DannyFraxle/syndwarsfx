/******************************************************************************/
// Syndicate Wars FX3D - OpenGL hardware renderer for Bullfrog titles.
/******************************************************************************/
/**                        2026 danny@fraxle.net                             **/
/******************************************************************************/
/** @file hwr_draw.c
 *     Per-frame top-level draw orchestration.
 * @par Purpose:
 *     Clears the frame and (as phases land) drives the floor, face, lighting,
 *     sprite and translucent passes by pulling geometry from the bound
 *     HwrSceneSource. In Phase 1 this only clears the colour/depth buffers so
 *     the GL path can be verified end to end before any game geometry exists.
 * @par  Copying and copyrights:
 *     This program is free software; you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation; either version 2 of the License, or
 *     (at your option) any later version.
 */
/******************************************************************************/
#include "hwr_api.h"
#include "hwr_gl.h"
#include "hwr_internal.h"
#include "hwr_lights.h"

void hwr_fpv_uniforms(GLuint prog, const HwrCamera *cam)
{
    GLint loc = glGetUniformLocation(prog, "uFpv");
    if (loc >= 0)
        glUniform1i(loc, cam->fpv ? 1 : 0);
    if (!cam->fpv)
        return;
    loc = glGetUniformLocation(prog, "uFpvView");
    if (loc >= 0)
        glUniformMatrix4fv(loc, 1, GL_FALSE, cam->fpv_view);
    loc = glGetUniformLocation(prog, "uFpvProj");
    if (loc >= 0)
        glUniformMatrix4fv(loc, 1, GL_FALSE, cam->fpv_proj);
    loc = glGetUniformLocation(prog, "uFpvBias");
    if (loc >= 0)
        glUniform1f(loc, hwr_lights_defaults().fpv_depth_bias);
}

int hwr_fpv_centre_depth(float *out_depth)
{
    int dw = 0, dh = 0;
    float d = 1.0f;

    if (!hwr_is_ready() || out_depth == NULL || glReadPixels == NULL)
        return 0;
    hwr_drawable_size(&dw, &dh);
    if (dw <= 0 || dh <= 0)
        return 0;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadBuffer(GL_BACK);
    glReadPixels(dw / 2, dh / 2, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &d);
    hwr_gl_check("hwr_fpv_centre_depth");
    *out_depth = d;
    return 1;
}


void hwr_scene_begin(void)
{
    if (!hwr_is_ready())
        return;
    hwr_sync_viewport();
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

void hwr_draw_frame(void)
{
    HwrCamera cam;

    if (!hwr_is_ready())
        return;

    if (hwr_source != NULL && hwr_source->begin_frame != NULL)
        hwr_source->begin_frame(hwr_source->ctx);

    /* Match the viewport to the camera the source reports, when available. */
    if (hwr_source != NULL && hwr_source->get_camera != NULL &&
        hwr_source->get_camera(hwr_source->ctx, &cam) == 0 &&
        cam.view_w > 0 && cam.view_h > 0) {
        glViewport(0, 0, cam.view_w, cam.view_h);
    }

    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    /* Phase 3+: floor, faces, lights, sprites and the translucent pass are
     * dispatched from here as each module lands. */

    hwr_gl_check("hwr_draw_frame");
}

/* hwr_sprites_render / hwr_sprites_reset live in hwr_sprite.c */
