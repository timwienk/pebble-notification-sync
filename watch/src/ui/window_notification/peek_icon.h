#pragma once
#include <pebble.h>

/**
 * PebbleOS's notification "peek": an app icon that unfolds from a dot to full size, then folds into the card's
 * banner. Each point of the icon travels on its own, in delayed groups, with a slight overshoot.
 */

/** Unfolds `icon` from a dot at the centre of `to` up to `to`. `angle` (TRIG_MAX_ANGLE) picks which side leads. */
void peek_icon_draw_unfold(GContext* ctx, GDrawCommandImage* icon, GRect to, AnimationProgress progress,
                           int32_t angle);

/**
 * Folds `icon` from `from` into `to`, the points nearest `to` first. PebbleOS folds the large icon for the first half
 * and the small one for the rest.
 */
void peek_icon_draw_fold(GContext* ctx, GDrawCommandImage* icon, GRect from, GRect to, AnimationProgress progress);

/** Frees the working copy of the icon. */
void peek_icon_release(void);

/**
 * PebbleOS's "moook" motion: a small anticipation, a quick move, an overshoot of a few pixels and a settle.
 * `mid_frames` lengthens the quick move.
 */
int32_t peek_moook(AnimationProgress progress, int32_t from, int32_t to, int32_t mid_frames);

/** How long a moook motion with `mid_frames` takes, in ms. */
uint32_t peek_moook_duration(int32_t mid_frames);
