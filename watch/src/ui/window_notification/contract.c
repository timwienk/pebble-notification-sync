// SPDX-FileCopyrightText: 2024 Google LLC
// SPDX-License-Identifier: Apache-2.0
// Ported from PebbleOS: services/compositor/default/compositor_modal_transitions.c and compositor_transitions.c.

#include "contract.h"
#include "../theme.h"
#include "connection/packets.h"

// compositor_modal_transitions.c: the modal contracts to a dot in the first half of its 800 ms.
#define CONTRACT_MS 400

#if defined(PBL_RECT)

static bool contracting;
static GDrawCommandSequence* sequence;
static Layer* overlay;
static AnimationProgress progress;

// The frames are drawn with red for the outline and green around it.
static bool recolor(GDrawCommand* command, const uint32_t index, void* context)
{
    (void)index;
    (void)context;
    const GColor outer = theme_is_dark() ? GColorDarkGray : GColorLightGray;
    if (gdraw_command_get_fill_color(command).argb == GColorGreen.argb)
    {
        gdraw_command_set_fill_color(command, outer);
    }
    if (gdraw_command_get_fill_color(command).argb == GColorRed.argb)
    {
        gdraw_command_set_fill_color(command, theme_fg());
    }
    if (gdraw_command_get_stroke_color(command).argb == GColorRed.argb)
    {
        gdraw_command_set_stroke_color(command, theme_fg());
    }
    return true;
}

static void overlay_update(Layer* layer, GContext* ctx)
{
    (void)layer;
    const uint32_t total = gdraw_command_sequence_get_total_duration(sequence);
    uint32_t elapsed = (uint32_t)(((uint64_t)progress * total) / ANIMATION_NORMALIZED_MAX);
    if (elapsed >= total)
    {
        elapsed = total - 1;
    }
    GDrawCommandFrame* frame = gdraw_command_sequence_get_frame_by_elapsed(sequence, elapsed);
    if (frame != NULL)
    {
        gdraw_command_frame_draw(ctx, sequence, frame, GPointZero);
    }
}

static void contract_update(Animation* animation, const AnimationProgress value)
{
    (void)animation;
    progress = value;
    layer_mark_dirty(overlay);
}

static void contract_teardown(Animation* animation)
{
    (void)animation;
    layer_remove_from_parent(overlay);
    layer_destroy(overlay);
    overlay = NULL;
    gdraw_command_sequence_destroy(sequence);
    sequence = NULL;
    contracting = false;
    send_close_me_without_animation();
}

static const AnimationImplementation contract_implementation = {
    .update = contract_update,
    .teardown = contract_teardown,
};

void contract_and_close(void)
{
    if (contracting)
    {
        return;
    }
    Window* window = window_stack_get_top_window();
    sequence = gdraw_command_sequence_create_with_resource(RESOURCE_ID_PEBBLEOS_MODAL_CONTRACT);
    Animation* animation = animation_create();
    if (window == NULL || sequence == NULL || animation == NULL)
    {
        if (animation != NULL)
        {
            animation_destroy(animation);
        }
        if (sequence != NULL)
        {
            gdraw_command_sequence_destroy(sequence);
            sequence = NULL;
        }
        send_close_me_without_animation();
        return;
    }
    const uint32_t frames = gdraw_command_sequence_get_num_frames(sequence);
    for (uint32_t i = 0; i < frames; i++)
    {
        GDrawCommandFrame* frame = gdraw_command_sequence_get_frame_by_index(sequence, i);
        gdraw_command_list_iterate(gdraw_command_frame_get_command_list(frame), recolor, NULL);
    }

    Layer* root = window_get_root_layer(window);
    overlay = layer_create(layer_get_bounds(root));
    layer_set_update_proc(overlay, overlay_update);
    layer_add_child(root, overlay);
    progress = 0;

    animation_set_duration(animation, CONTRACT_MS);
    animation_set_curve(animation, AnimationCurveLinear);
    animation_set_implementation(animation, &contract_implementation);
    contracting = true;
    animation_schedule(animation);
}

#else

void contract_and_close(void)
{
    send_close_me_without_animation();
}

#endif
