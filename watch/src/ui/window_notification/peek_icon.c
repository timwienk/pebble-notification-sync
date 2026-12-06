// SPDX-FileCopyrightText: 2024 Google LLC
// SPDX-License-Identifier: Apache-2.0
//
// Ported from PebbleOS: applib/ui/kino/kino_reel/unfold.c and scale_segmented.c,
// applib/graphics/gdraw_command_transforms.c, applib/ui/animation_timing.c and animation_interpolate.c.
// The firmware works on its own draw command internals; this does the same through the SDK's point accessors.

#include "peek_icon.h"

#include <stdlib.h>

#define FRAME_MS 33

// unfold.h, scale_segmented.h: fractions of the whole animation, as numerator / denominator.
#define UNFOLD_POINT_NUM 1
#define UNFOLD_POINT_DEN 6
#define UNFOLD_EFFECT_NUM 3
#define UNFOLD_EFFECT_DEN 4
#define UNFOLD_GROUPS 3
#define UNFOLD_EXPAND 8
// peek_layer.c: dot_diameter 9, so the dot starts as a stroke of twice its radius.
#define UNFOLD_DOT_STROKE 8
#define FOLD_POINT_NUM 2
#define FOLD_POINT_DEN 3
#define FOLD_EFFECT_NUM 2
#define FOLD_EFFECT_DEN 3
#define FOLD_EXPAND 10
#define FOLD_BOUNCE 20

typedef enum
{
    LookupNone,
    LookupAngle,
    LookupDistance,
} LookupKind;

// A copy of the icon whose points are rewritten for each frame.
static GDrawCommandImage* work;
static GDrawCommandImage* work_source;

// For each point, in drawing order: when it starts to move.
static uint16_t* lookup;
static uint16_t lookup_count;
static uint16_t lookup_max_index;
static LookupKind lookup_kind;
static GPoint lookup_reference;
static int32_t lookup_angle;
static GDrawCommandImage* lookup_source;

// ------------------------------------------------------------------------------------------------ timing

static const uint16_t ease_in_out_table[] = {
    0, 128, 512, 1152, 2048, 3200, 4608, 6272, 8192, 10368, 12800, 15488, 18432, 21632, 25088, 28800, 32770,
    36737, 40449, 43905, 47105, 50049, 52737, 55169, 57345, 59265, 60929, 62337, 63488, 64384, 65024, 65408,
    65535,
};

static int32_t ease_in_out(int32_t progress)
{
    const int32_t max_entry = ARRAY_LENGTH(ease_in_out_table) - 1;
    if (progress <= 0)
    {
        return 0;
    }
    if (progress >= ANIMATION_NORMALIZED_MAX)
    {
        return ANIMATION_NORMALIZED_MAX;
    }
    const int32_t stride = ANIMATION_NORMALIZED_MAX / max_entry;
    const int32_t index = (progress * max_entry) / ANIMATION_NORMALIZED_MAX;
    const int32_t from = ease_in_out_table[index];
    const int32_t delta = ease_in_out_table[index + 1] - from;
    return from + (delta * (progress - index * stride)) / stride;
}

static int32_t clip(const int32_t progress)
{
    return progress < 0 ? 0 : (progress > ANIMATION_NORMALIZED_MAX ? ANIMATION_NORMALIZED_MAX : progress);
}

/** animation_timing_segmented: the share of `progress` that segment `index` of `count` has played. */
static int32_t segmented(const int32_t progress, const int32_t index, const int32_t count, const int32_t num,
                         const int32_t den)
{
    if (index < 0)
    {
        return ANIMATION_NORMALIZED_MAX;
    }
    if (index >= count)
    {
        return 0;
    }
    const int32_t duration_per_item = (int32_t)(((int64_t)ANIMATION_NORMALIZED_MAX * num) / den);
    const int32_t delay_per_item = (ANIMATION_NORMALIZED_MAX - duration_per_item) / count;
    const int32_t offset = progress - index * delay_per_item;
    if (offset < 0)
    {
        return 0;
    }
    const int64_t relative = ((int64_t)offset * den) / num;
    return relative > ANIMATION_NORMALIZED_MAX ? ANIMATION_NORMALIZED_MAX : (int32_t)relative;
}

static int32_t interpolate(const int32_t progress, const int32_t from, const int32_t to)
{
    return from + (int32_t)(((int64_t)ease_in_out(progress) * (to - from)) / ANIMATION_NORMALIZED_MAX);
}

static const int32_t moook_in[] = {0, 1, 20};
static const int32_t moook_out[] = {4, 2, 1, 0};

int32_t peek_moook(const AnimationProgress progress, const int32_t from, const int32_t to, const int32_t mid_frames)
{
    const int32_t direction = from == to ? 0 : (from < to ? 1 : -1);
    if (direction == 0 || progress >= ANIMATION_NORMALIZED_MAX)
    {
        return to;
    }
    const int32_t frames_in = ARRAY_LENGTH(moook_in);
    const int32_t total = frames_in + mid_frames + ARRAY_LENGTH(moook_out);
    int32_t frame = (progress * total + ANIMATION_NORMALIZED_MAX / (2 * total)) / ANIMATION_NORMALIZED_MAX;
    frame = frame < 0 ? 0 : (frame > total - 1 ? total - 1 : frame);
    if (frame < frames_in)
    {
        return from + direction * moook_in[frame];
    }
    if (frame < frames_in + mid_frames)
    {
        const int64_t shifted = progress - ((int64_t)frames_in * ANIMATION_NORMALIZED_MAX) / total;
        const int32_t mid = (int32_t)((total * shifted) / mid_frames);
        const int32_t mid_from = from + direction * moook_in[frames_in - 1];
        const int32_t mid_to = to + direction * moook_out[0];
        return mid_from + (int32_t)(((int64_t)mid * (mid_to - mid_from)) / ANIMATION_NORMALIZED_MAX);
    }
    return to + direction * moook_out[frame - frames_in - mid_frames];
}

uint32_t peek_moook_duration(const int32_t mid_frames)
{
    return (ARRAY_LENGTH(moook_in) + mid_frames + ARRAY_LENGTH(moook_out)) * FRAME_MS;
}

// ------------------------------------------------------------------------------------------------ working copy

static bool same_shape(GDrawCommandImage* a, GDrawCommandImage* b)
{
    GDrawCommandList* list_a = gdraw_command_image_get_command_list(a);
    GDrawCommandList* list_b = gdraw_command_image_get_command_list(b);
    const uint32_t count = gdraw_command_list_get_num_commands(list_a);
    if (count != gdraw_command_list_get_num_commands(list_b))
    {
        return false;
    }
    for (uint32_t c = 0; c < count; c++)
    {
        if (gdraw_command_get_num_points(gdraw_command_list_get_command(list_a, c)) !=
            gdraw_command_get_num_points(gdraw_command_list_get_command(list_b, c)))
        {
            return false;
        }
    }
    return true;
}

static void free_lookup(void)
{
    free(lookup);
    lookup = NULL;
    lookup_count = 0;
    lookup_kind = LookupNone;
    lookup_source = NULL;
}

void peek_icon_release(void)
{
    if (work != NULL)
    {
        gdraw_command_image_destroy(work);
        work = NULL;
    }
    work_source = NULL;
    free_lookup();
}

/** Puts the icon's own points, radii and strokes back into the working copy. */
static bool reset_work(GDrawCommandImage* icon)
{
    if (work == NULL || work_source != icon || !same_shape(work, icon))
    {
        peek_icon_release();
        work = gdraw_command_image_clone(icon);
        if (work == NULL)
        {
            return false;
        }
        work_source = icon;
    }
    GDrawCommandList* source = gdraw_command_image_get_command_list(icon);
    GDrawCommandList* target = gdraw_command_image_get_command_list(work);
    const uint32_t count = gdraw_command_list_get_num_commands(source);
    for (uint32_t c = 0; c < count; c++)
    {
        GDrawCommand* from = gdraw_command_list_get_command(source, c);
        GDrawCommand* to = gdraw_command_list_get_command(target, c);
        const uint16_t points = gdraw_command_get_num_points(from);
        for (uint16_t i = 0; i < points; i++)
        {
            gdraw_command_set_point(to, i, gdraw_command_get_point(from, i));
        }
        if (gdraw_command_get_type(from) == GDrawCommandTypeCircle)
        {
            gdraw_command_set_radius(to, gdraw_command_get_radius(from));
        }
        gdraw_command_set_stroke_width(to, gdraw_command_get_stroke_width(from));
    }
    return true;
}

// ------------------------------------------------------------------------------------------------ delay lookup

static GPoint whole_pixels(GDrawCommand* command, const uint16_t index)
{
    GPoint point = gdraw_command_get_point(command, index);
    if (gdraw_command_get_type(command) == GDrawCommandTypePrecisePath)
    {
        point.x >>= 3;
        point.y >>= 3;
    }
    return point;
}

static int32_t positive_modulo(const int32_t value, const int32_t modulus)
{
    const int32_t rest = value % modulus;
    return rest < 0 ? rest + modulus : rest;
}

static int32_t angle_key(const GPoint point, const GPoint origin, const int32_t angle)
{
    const int32_t turn = positive_modulo(atan2_lookup(point.y - origin.y, point.x - origin.x) + angle, TRIG_MAX_ANGLE);
    return abs(turn - TRIG_MAX_ANGLE / 2);
}

static int32_t distance_key(const GPoint point, const GPoint target)
{
    const int32_t dx = point.x - target.x;
    const int32_t dy = point.y - target.y;
    return dx * dx + dy * dy;
}

/**
 * gdraw_command_list_create_index_lookup: sorts the points by angle around, or distance to, `reference`, then gives
 * each point (in drawing order) the sorted position of its first equal point, so points that coincide move together.
 * `built` says whether it was worked out afresh rather than reused.
 */
static bool build_lookup(GDrawCommandImage* icon, const LookupKind kind, const GPoint reference, const int32_t angle,
                         bool* built)
{
    *built = false;
    if (lookup != NULL && lookup_source == icon && lookup_kind == kind && lookup_reference.x == reference.x &&
        lookup_reference.y == reference.y && lookup_angle == angle)
    {
        return true;
    }
    free_lookup();

    GDrawCommandList* list = gdraw_command_image_get_command_list(icon);
    const uint32_t commands = gdraw_command_list_get_num_commands(list);
    uint16_t count = 0;
    for (uint32_t c = 0; c < commands; c++)
    {
        count += gdraw_command_get_num_points(gdraw_command_list_get_command(list, c));
    }
    if (count == 0)
    {
        return false;
    }

    GPoint* points = malloc(count * sizeof(GPoint));
    int32_t* keys = malloc(count * sizeof(int32_t));
    uint16_t* order = malloc(count * sizeof(uint16_t));
    lookup = malloc(count * sizeof(uint16_t));
    if (points == NULL || keys == NULL || order == NULL || lookup == NULL)
    {
        free(points);
        free(keys);
        free(order);
        free_lookup();
        return false;
    }

    uint16_t n = 0;
    for (uint32_t c = 0; c < commands; c++)
    {
        GDrawCommand* command = gdraw_command_list_get_command(list, c);
        const uint16_t command_points = gdraw_command_get_num_points(command);
        for (uint16_t i = 0; i < command_points; i++)
        {
            points[n] = whole_pixels(command, i);
            keys[n] = kind == LookupAngle ? angle_key(points[n], reference, angle) : distance_key(points[n], reference);
            order[n] = n;
            n++;
        }
    }

    // Insertion sort: icons have a few dozen points, and equal keys keep their drawing order.
    for (uint16_t i = 1; i < count; i++)
    {
        const uint16_t value = order[i];
        int32_t j = i - 1;
        while (j >= 0 && keys[order[j]] > keys[value])
        {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = value;
    }

    for (uint16_t i = 0; i < count; i++)
    {
        lookup[i] = i;
        for (uint16_t j = 0; j < count; j++)
        {
            if (points[order[j]].x == points[i].x && points[order[j]].y == points[i].y)
            {
                lookup[i] = j;
                break;
            }
        }
    }
    free(points);
    free(keys);
    free(order);

    lookup_count = count;
    lookup_max_index = count - 1;
    lookup_kind = kind;
    lookup_reference = reference;
    lookup_angle = angle;
    lookup_source = icon;
    *built = true;
    return true;
}

/** gpoint_index_lookup_set_groups: holds back each later group of points by one group's worth of steps. */
static void lookup_set_groups(const int groups)
{
    const int per_group = lookup_count / groups;
    if (per_group == 0)
    {
        return;
    }
    for (int g = groups - 1; g >= 1; g--)
    {
        const int delay_index = g * per_group;
        if (delay_index >= lookup_max_index)
        {
            continue;
        }
        lookup_max_index += per_group;
        for (uint16_t i = 0; i < lookup_count; i++)
        {
            if (lookup[i] >= delay_index)
            {
                lookup[i] += per_group;
            }
        }
    }
}

// ------------------------------------------------------------------------------------------------ segmented scale

static int32_t scale_coordinate(const int32_t value, const int32_t size, const int32_t from_range,
                                const int32_t to_range, const int32_t from_min, const int32_t to_min,
                                const int32_t progress)
{
    const int32_t scaled =
        size != 0 ? value + (value * interpolate(progress, from_range - size, to_range - size)) / size : value;
    return scaled + interpolate(progress, from_min, to_min);
}

typedef struct
{
    int32_t point_num;
    int32_t point_den;
} PointTiming;

/** gdraw_command_list_scale_segmented_to: moves every point from `from` to `to`, each in its own time slot. */
static void scale_segmented(const GSize size, GRect from, GRect to, const int32_t progress, const PointTiming timing,
                            const bool is_offset)
{
    GPoint offset = GPointZero;
    if (is_offset)
    {
        offset = from.origin;
        to.origin.x -= from.origin.x;
        to.origin.y -= from.origin.y;
        from.origin = GPointZero;
    }

    GDrawCommandList* list = gdraw_command_image_get_command_list(work);
    const uint32_t commands = gdraw_command_list_get_num_commands(list);
    uint16_t k = 0;
    for (uint32_t c = 0; c < commands; c++)
    {
        GDrawCommand* command = gdraw_command_list_get_command(list, c);
        // Precise paths count in eighths of a pixel.
        const int32_t unit = gdraw_command_get_type(command) == GDrawCommandTypePrecisePath ? 8 : 1;
        const uint16_t points = gdraw_command_get_num_points(command);
        for (uint16_t i = 0; i < points && k < lookup_count; i++, k++)
        {
            GPoint point = gdraw_command_get_point(command, i);
            int32_t x = point.x - offset.x * unit;
            int32_t y = point.y - offset.y * unit;
            const int32_t t = segmented(progress, lookup[k], lookup_max_index + 1, timing.point_num, timing.point_den);
            x = scale_coordinate(x, size.w * unit, from.size.w * unit, to.size.w * unit, from.origin.x * unit,
                                 to.origin.x * unit, t);
            y = scale_coordinate(y, size.h * unit, from.size.h * unit, to.size.h * unit, from.origin.y * unit,
                                 to.origin.y * unit, t);
            point.x = (int16_t)(x + offset.x * unit);
            point.y = (int16_t)(y + offset.y * unit);
            gdraw_command_set_point(command, i, point);
        }
    }
}

typedef struct
{
    GRect from;
    GRect to;
    int16_t expand;
    GPoint bounce;
    PointTiming points;
    int32_t effect_num;
    int32_t effect_den;
} SegmentedScale;

/** scale_segmented.c prv_apply_transform: overshoot past `to` (expand and bounce), then settle on it. */
static void apply_two_stage(const GSize size, const SegmentedScale* scale, const int32_t progress)
{
    GRect intermediate = GRect(scale->to.origin.x - scale->expand + scale->bounce.x,
                               scale->to.origin.y - scale->expand + scale->bounce.y,
                               scale->to.size.w + 2 * scale->expand, scale->to.size.h + 2 * scale->expand);
    const int32_t first = segmented(progress, 0, 2, scale->effect_num, scale->effect_den);
    scale_segmented(size, scale->from, intermediate, first, scale->points, false);
    const int32_t second = segmented(progress, 1, 2, scale->effect_num, scale->effect_den);
    scale_segmented(intermediate.size, intermediate, scale->to, second, scale->points, true);
}

/**
 * Strokes and circles follow the icon's size as it unfolds: strokes from `from_eighths` (eighths of a pixel) to the
 * icon's own at `to_width`, circles from nothing.
 */
static void scale_strokes(const GSize size, const int32_t from_eighths, const int16_t to_width,
                          const int32_t stroke_progress, const int32_t size_progress)
{
    GDrawCommandList* source = gdraw_command_image_get_command_list(work_source);
    GDrawCommandList* target = gdraw_command_image_get_command_list(work);
    const uint32_t count = gdraw_command_list_get_num_commands(source);
    const int32_t width = interpolate(size_progress, 0, to_width);
    for (uint32_t c = 0; c < count; c++)
    {
        GDrawCommand* from = gdraw_command_list_get_command(source, c);
        GDrawCommand* to = gdraw_command_list_get_command(target, c);
        const int32_t native = gdraw_command_get_stroke_width(from) * 8;
        if (native > 0 && size.w > 0)
        {
            const int32_t end = native * to_width / size.w;
            const int32_t eighths =
                from_eighths + (int32_t)(((int64_t)stroke_progress * (end - from_eighths)) / ANIMATION_NORMALIZED_MAX);
            const int32_t pixels = (eighths + 4) >> 3;
            gdraw_command_set_stroke_width(to, pixels > 0 ? pixels : 1);
        }
        if (gdraw_command_get_type(from) == GDrawCommandTypeCircle && size.w > 0)
        {
            gdraw_command_set_radius(to, gdraw_command_get_radius(from) * width / size.w);
        }
    }
}

// ------------------------------------------------------------------------------------------------ public

void peek_icon_draw_unfold(GContext* ctx, GDrawCommandImage* icon, const GRect to, const AnimationProgress progress,
                           const int32_t angle)
{
    if (icon == NULL || !reset_work(icon))
    {
        return;
    }
    const GSize size = gdraw_command_image_get_bounds_size(icon);
    bool built;
    if (!build_lookup(icon, LookupAngle, GPoint(size.w / 2, size.h / 2), angle, &built))
    {
        return;
    }
    if (built)
    {
        lookup_set_groups(UNFOLD_GROUPS);
    }

    const SegmentedScale scale = {
        .from = GRect(to.origin.x + to.size.w / 2, to.origin.y + to.size.h / 2, 0, 0),
        .to = to,
        .expand = UNFOLD_EXPAND,
        .points = {UNFOLD_POINT_NUM, UNFOLD_POINT_DEN},
        .effect_num = UNFOLD_EFFECT_NUM,
        .effect_den = UNFOLD_EFFECT_DEN,
    };
    apply_two_stage(size, &scale, progress);
    // unfold.c: the dot's thick stroke thins to the icon's own over the first quarter.
    scale_strokes(size, UNFOLD_DOT_STROKE * 8, to.size.w, ease_in_out(clip(4 * (int32_t)progress)), progress);
    gdraw_command_image_draw(ctx, work, GPointZero);
}

static int32_t isqrt(int32_t value)
{
    int32_t root = 0;
    int32_t bit = 1 << 30;
    while (bit > value)
    {
        bit >>= 2;
    }
    while (bit != 0)
    {
        if (value >= root + bit)
        {
            value -= root + bit;
            root = (root >> 1) + bit;
        }
        else
        {
            root >>= 1;
        }
        bit >>= 2;
    }
    return root;
}

void peek_icon_draw_fold(GContext* ctx, GDrawCommandImage* icon, const GRect from, const GRect to,
                         const AnimationProgress progress)
{
    if (icon == NULL || !reset_work(icon))
    {
        return;
    }
    const GSize size = gdraw_command_image_get_bounds_size(icon);
    // peek_layer.c peek_layer_set_scale_to_image: the points nearest the destination lead.
    const GPoint target = GPoint(to.origin.x + to.size.w / 2 - (from.origin.x + from.size.w / 2) + size.w / 2,
                                 to.origin.y + to.size.h / 2 - (from.origin.y + from.size.h / 2) + size.h / 2);
    bool built;
    if (!build_lookup(icon, LookupDistance, target, 0, &built))
    {
        return;
    }

    GPoint bounce = GPointZero;
    const int32_t dx = to.origin.x - from.origin.x;
    const int32_t dy = to.origin.y - from.origin.y;
    const int32_t magnitude = isqrt(dx * dx + dy * dy);
    if (magnitude > 0)
    {
        bounce = GPoint(FOLD_BOUNCE * dx / magnitude, FOLD_BOUNCE * dy / magnitude);
    }
    const SegmentedScale scale = {
        .from = from,
        .to = to,
        .expand = FOLD_EXPAND,
        .bounce = bounce,
        .points = {FOLD_POINT_NUM, FOLD_POINT_DEN},
        .effect_num = FOLD_EFFECT_NUM,
        .effect_den = FOLD_EFFECT_DEN,
    };
    // Strokes and circles keep their own size, as in scale_segmented.c.
    apply_two_stage(size, &scale, progress);
    gdraw_command_image_draw(ctx, work, GPointZero);
}
