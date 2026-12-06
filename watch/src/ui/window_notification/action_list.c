#include "action_list.h"
#include <string.h>
#include "../theme.h"

static AppTimer* action_retry_timer = NULL;

#include <pebble.h>

#include "window_notification.h"
#include "detail_window.h"
#include "notification_store.h"
#include "round_actions.h"
#include "card.h"
#include "commons/connection/bluetooth.h"
#include "connection/packets.h"
#include "contract.h"

typedef struct
{
    uint8_t action_id;
    uint8_t menu_id;
    bool voice;
} MenuActionData;

static ActionMenu* action_menu;
static Layer* inline_action_layer;
static MenuActionData action_data[MAX_NOTIFICATION_ACTIONS];
static MenuActionData active_voice_action;
static uint8_t active_voice_notification_id;
static bool active_voice_action_valid;
static bool action_send_in_progress;
static uint16_t selected_action_index;
static uint8_t sent_notification_id;
static uint8_t sent_action_id;
static uint8_t sent_menu_id;

static void send_notification_voice(void);
static void confirm_action(uint8_t notification_id, uint8_t action_id, uint8_t menu_id, const char* text);

static uint16_t get_num_actions(void)
{
    if (window_notification_data.currently_displayed_menu_id == 0)
    {
        return window_notification_data.num_actions;
    }

    return window_notification_data.num_submenu_actions;
}

static Action* get_actions(void)
{
    if (window_notification_data.currently_displayed_menu_id == 0)
    {
        return window_notification_data.actions;
    }

    return window_notification_data.submenu_actions;
}

static void close_current_menu(const bool animated)
{
    if (inline_action_layer != NULL && PBL_IF_ROUND_ELSE(true, false))
    {
        // Round: the bubble swings back up into the banner first; on_round_actions_closed finishes up.
        round_actions_close(animated);
        return;
    }

    if (inline_action_layer != NULL)
    {
        layer_destroy(inline_action_layer);
        inline_action_layer = NULL;
        window_notification_data.menu_displayed = false;
        window_notification_ui_on_menu_closed();
        return;
    }

    if (action_menu == NULL)
    {
        window_notification_data.menu_displayed = false;
        return;
    }

    action_menu_close(action_menu, animated);
}

static void on_action_menu_closed(ActionMenu* menu, const ActionMenuItem* performed_action, void* context)
{
    ActionMenuLevel* root_level = action_menu_get_root_level(menu);
    if (root_level != NULL)
    {
        action_menu_hierarchy_destroy(root_level, NULL, NULL);
    }

    if (action_menu == menu)
    {
        // The app owns touch everywhere else (raw subscription); the system menu only while it is up.
        app_touch_navigation_enable(false);
        action_menu = NULL;
        window_notification_data.menu_displayed = false;
        window_notification_ui_on_menu_closed();
    }
}

static void on_sending_finished(const bool success)
{
    action_send_in_progress = false;
    if (success)
    {
        if (window_notification_data.open_menu_on_success != 0)
        {
            window_notification_data.currently_displayed_menu_id = window_notification_data.open_menu_on_success;
            window_notification_data.open_menu_on_success = 0;
            if (inline_action_layer != NULL)
            {
                selected_action_index = 0;
                layer_mark_dirty(inline_action_layer);
                round_actions_selection_changed(false);
                return;
            }

            close_current_menu(false);
            window_notification_action_list_show();
        }
        else
        {
            // Dismiss is always action 0 of the main menu (see the phone's NotificationProcessor).
            const bool dismissed = sent_menu_id == 0 && sent_action_id == 0;
            close_current_menu(!dismissed);
            if (dismissed)
            {
                window_notification_ui_on_dismiss_sent(sent_notification_id);
            }
            else if (window_notification_ui_is_popup_session())
            {
                // Like a PebbleOS popup: acting on the notification ends the interruption.
                contract_and_close();
            }
        }
    }
    else
    {
        if (action_menu != NULL)
        {
            action_menu_unfreeze(action_menu);
        }
        vibes_double_pulse();
    }
}

static void action_selected(ActionMenu* menu, const ActionMenuItem* item, void* context)
{
    if (action_send_in_progress)
    {
        return;
    }

    MenuActionData* data = action_menu_item_get_action_data(item);
    if (data == NULL)
    {
        vibes_double_pulse();
        return;
    }

    if (data->voice)
    {
        active_voice_action = *data;
        active_voice_notification_id = window_notification_data.currently_selected_bucket;
        active_voice_action_valid = true;
        action_menu_freeze(menu);
        send_notification_voice();
        return;
    }

    confirm_action(window_notification_data.currently_selected_bucket, data->action_id, data->menu_id, NULL);
}

static bool should_use_menu_layer_actions(void)
{
    // Round draws its own menu (round_actions.c) instead of the system one with its coloured ring.
    return PBL_PLATFORM_TYPE_CURRENT == PlatformTypeBasalt || PBL_IF_ROUND_ELSE(true, false);
}

static void select_action_data(const MenuActionData data)
{
    if (data.voice)
    {
        const bool was_inline_action = inline_action_layer != NULL;
        if (was_inline_action)
        {
            close_current_menu(false);
        }
        active_voice_action = data;
        active_voice_notification_id = window_notification_data.currently_selected_bucket;
        active_voice_action_valid = true;
        action_send_in_progress = true;
        send_notification_voice();
        return;
    }

    confirm_action(window_notification_data.currently_selected_bucket, data.action_id, data.menu_id, NULL);
}

static void inline_action_layer_update(Layer* layer, GContext* ctx)
{
    const GRect bounds = layer_get_bounds(layer);
    const uint16_t num_actions = get_num_actions();
    Action* actions = get_actions();
    const int16_t header_height = card_scaled_points(18) + 8;
    const int16_t row_height = card_scaled_points(24) + 4;
    int16_t visible_rows = (bounds.size.h - header_height) / row_height;
    if (visible_rows < 1)
    {
        visible_rows = 1;
    }
    uint16_t first_row = 0;

    if (selected_action_index >= visible_rows)
    {
        first_row = selected_action_index - visible_rows + 1;
    }

    graphics_context_set_fill_color(ctx, theme_bg());
    graphics_fill_rect(ctx, bounds, 0, GCornerNone);
    graphics_context_set_text_color(ctx, theme_fg());
    graphics_draw_text(ctx,
                       "Actions",
                       card_scaled_font(18, true),
                       GRect(0, 2, bounds.size.w, header_height),
                       GTextOverflowModeTrailingEllipsis,
                       GTextAlignmentCenter,
                       NULL);

    for (uint16_t visible_index = 0; visible_index < visible_rows; visible_index++)
    {
        const uint16_t action_index = first_row + visible_index;
        if (action_index >= num_actions)
        {
            break;
        }

        const GRect row = GRect(0, header_height + (visible_index * row_height), bounds.size.w, row_height);
        if (action_index == selected_action_index)
        {
            graphics_context_set_fill_color(ctx, theme_fg());
            graphics_fill_rect(ctx, row, 0, GCornerNone);
            graphics_context_set_text_color(ctx, theme_bg());
        }
        else
        {
            graphics_context_set_text_color(ctx, theme_fg());
        }

        graphics_draw_text(ctx,
                           actions[action_index].text,
                           card_scaled_font(24, true),
                           GRect(row.origin.x + 6, row.origin.y - 2, row.size.w - 12, row.size.h),
                           GTextOverflowModeTrailingEllipsis,
                           GTextAlignmentLeft,
                           NULL);
    }
}

#if PBL_ROUND
static uint16_t round_count(void)
{
    return get_num_actions();
}

static const char* round_text(const uint16_t index)
{
    return index < get_num_actions() ? get_actions()[index].text : "";
}

static uint16_t round_selected(void)
{
    return selected_action_index;
}

static void on_round_actions_closed(void)
{
    inline_action_layer = NULL;
    window_notification_data.menu_displayed = false;
    window_notification_ui_on_menu_closed();
}

static void round_tapped(const uint16_t index)
{
    if (index >= get_num_actions() || action_send_in_progress)
    {
        return;
    }
    selected_action_index = index;
    round_actions_selection_changed(true);
    window_notification_action_select();
}

static void round_move(const int8_t rows)
{
    for (int8_t i = 0; i < rows; i++)
    {
        window_notification_action_list_move_down();
    }
    for (int8_t i = 0; i > rows; i--)
    {
        window_notification_action_list_move_up();
    }
}

static void round_back(void)
{
    window_notification_action_list_hide();
}

static const RoundActionsCallbacks round_callbacks = {
    .count = round_count,
    .text = round_text,
    .selected = round_selected,
    .closed = on_round_actions_closed,
    .tapped = round_tapped,
    .move = round_move,
    .back = round_back,
};
#endif

static bool show_inline_actions(void)
{
    Window* window = window_stack_get_top_window();
    if (window == NULL)
    {
        return false;
    }

#if PBL_ROUND
    selected_action_index = 0;
    const NotificationItem* item =
        notification_store_item_by_bucket(window_notification_data.currently_selected_bucket);
    inline_action_layer = round_actions_open(window, window_notification_ui_get_primary_color(),
                                             item != NULL ? item->icon_id : 0, detail_window_banner_bottom(),
                                             &round_callbacks);
    if (inline_action_layer == NULL)
    {
        return false;
    }
    window_notification_data.menu_displayed = true;
    action_send_in_progress = false;
    return true;
#endif

    Layer* window_layer = window_get_root_layer(window);
    if (window_layer == NULL)
    {
        return false;
    }

    inline_action_layer = layer_create(layer_get_bounds(window_layer));
    if (inline_action_layer == NULL)
    {
        return false;
    }

    layer_set_update_proc(inline_action_layer, inline_action_layer_update);
    layer_add_child(window_layer, inline_action_layer);
    selected_action_index = 0;
    window_notification_data.menu_displayed = true;
    action_send_in_progress = false;
    return true;
}

void window_notification_action_list_init(const Window* window)
{
    action_menu = NULL;
    inline_action_layer = NULL;
    active_voice_notification_id = 0;
    active_voice_action_valid = false;
    action_send_in_progress = false;
    selected_action_index = 0;
}

void window_notification_action_list_deinit()
{
    if (action_retry_timer != NULL)
    {
        // Leaving the window abandons an action that has not gone out yet.
        app_timer_cancel(action_retry_timer);
        action_retry_timer = NULL;
        action_send_in_progress = false;
    }
    close_current_menu(false);

    if (action_menu != NULL)
    {
        action_menu_close(action_menu, false);
        action_menu = NULL;
    }
    app_touch_navigation_enable(false);

    active_voice_action_valid = false;
    active_voice_notification_id = 0;
    action_send_in_progress = false;
    selected_action_index = 0;
    window_notification_data.menu_displayed = false;
}

void window_notification_action_list_show()
{
    if (get_num_actions() == 0)
    {
        vibes_double_pulse();
        return;
    }

    if (should_use_menu_layer_actions())
    {
        if (inline_action_layer != NULL)
        {
            // Round: reopens if it was on its way out.
            if (PBL_IF_ROUND_ELSE(true, false))
            {
                show_inline_actions();
            }
            layer_mark_dirty(inline_action_layer);
            return;
        }
        if (!show_inline_actions())
        {
            window_notification_data.menu_displayed = false;
            vibes_double_pulse();
        }
        return;
    }

    if (action_menu != NULL)
    {
        action_menu_close(action_menu, false);
        action_menu = NULL;
    }

    const uint16_t num_actions = get_num_actions();
    ActionMenuLevel* root_level = action_menu_level_create(num_actions);
    if (root_level == NULL)
    {
        window_notification_data.menu_displayed = false;
        vibes_double_pulse();
        return;
    }
    Action* actions = get_actions();

    for (uint16_t i = 0; i < num_actions; i++)
    {
        action_data[i].action_id = actions[i].id;
        action_data[i].menu_id = window_notification_data.currently_displayed_menu_id;
        action_data[i].voice = actions[i].voice;
        if (!action_menu_level_add_action(root_level, actions[i].text, action_selected, &action_data[i]))
        {
            action_menu_hierarchy_destroy(root_level, NULL, NULL);
            window_notification_data.menu_displayed = false;
            vibes_double_pulse();
            return;
        }
    }

    ActionMenuConfig config = {
        .root_level = root_level,
        .context = NULL,
        .colors = {
            .background = window_notification_ui_get_primary_color(),
            .foreground = GColorWhite,
        },
        .will_close = NULL,
        .did_close = on_action_menu_closed,
        .align = ActionMenuAlignCenter,
    };

    window_notification_data.menu_displayed = true;
    // Let the system's touch handling drive its ActionMenu (tap an action, drag to scroll, swipe back).
    app_touch_navigation_enable(true);
    action_menu = action_menu_open(&config);
    if (action_menu == NULL)
    {
        app_touch_navigation_enable(false);
        action_menu_hierarchy_destroy(root_level, NULL, NULL);
        window_notification_data.menu_displayed = false;
        vibes_double_pulse();
    }
}

void window_notification_action_list_hide()
{
    close_current_menu(true);
}

void window_notification_action_list_hide_now()
{
    close_current_menu(false);
}

static bool inline_accepts_input(void)
{
    return inline_action_layer != NULL && !action_send_in_progress &&
        PBL_IF_ROUND_ELSE(round_actions_accepts_input(), true);
}

void window_notification_action_list_move_up()
{
    if (!inline_accepts_input())
    {
        return;
    }

    if (selected_action_index > 0)
    {
        selected_action_index--;
        layer_mark_dirty(inline_action_layer);
        round_actions_selection_changed(true);
    }
    else
    {
        vibes_short_pulse();
    }
}

void window_notification_action_list_move_down()
{
    if (!inline_accepts_input())
    {
        return;
    }

    if (selected_action_index + 1 < get_num_actions())
    {
        selected_action_index++;
        layer_mark_dirty(inline_action_layer);
        round_actions_selection_changed(true);
    }
    else
    {
        vibes_short_pulse();
    }
}

void window_notification_action_select()
{
    if (!inline_accepts_input() || selected_action_index >= get_num_actions())
    {
        return;
    }

    Action* actions = get_actions();
    select_action_data((MenuActionData){
        .action_id = actions[selected_action_index].id,
        .menu_id = window_notification_data.currently_displayed_menu_id,
        .voice = actions[selected_action_index].voice,
    });
}

#define ACTION_SEND_RETRY_MS 250
#define ACTION_SEND_ATTEMPTS 8

static int action_attempts_left = 0;
static char action_text[301];
static bool action_has_text = false;

static void try_send_action(void* context)
{
    (void)context;
    action_retry_timer = NULL;
    if (send_action_trigger(sent_notification_id, sent_action_id, sent_menu_id,
                            action_has_text ? action_text : NULL))
    {
        bluetooth_register_sending_finish(on_sending_finished);
        return;
    }

    // The outbox is often busy for a moment (a prefetch, a sync answer): try again shortly instead of failing.
    if (--action_attempts_left > 0)
    {
        action_retry_timer = app_timer_register(ACTION_SEND_RETRY_MS, try_send_action, NULL);
        return;
    }

    action_send_in_progress = false;
    vibes_double_pulse();
    if (action_menu != NULL)
    {
        action_menu_unfreeze(action_menu);
    }
}

static void confirm_action(const uint8_t notification_id, const uint8_t action_id, const uint8_t menu_id, const char* text)
{
    action_send_in_progress = true;
    sent_notification_id = notification_id;
    sent_action_id = action_id;
    sent_menu_id = menu_id;
    action_has_text = text != NULL;
    if (action_has_text)
    {
        strncpy(action_text, text, sizeof(action_text) - 1);
        action_text[sizeof(action_text) - 1] = '\0';
    }
    if (action_menu != NULL)
    {
        action_menu_freeze(action_menu);
    }
    if (action_retry_timer != NULL)
    {
        app_timer_cancel(action_retry_timer);
        action_retry_timer = NULL;
    }
    action_attempts_left = ACTION_SEND_ATTEMPTS;
    try_send_action(NULL);
}

static void voice_callback(DictationSession* session, DictationSessionStatus status, char* transcription, void* context)
{
    if (status == DictationSessionStatusSuccess && active_voice_action_valid)
    {
        confirm_action(
            active_voice_notification_id,
            active_voice_action.action_id,
            active_voice_action.menu_id,
            transcription
        );
    }
    else if (action_menu != NULL)
    {
        action_send_in_progress = false;
        action_menu_unfreeze(action_menu);
    }
    else
    {
        action_send_in_progress = false;
    }

    active_voice_action_valid = false;
    active_voice_notification_id = 0;
    dictation_session_destroy(session);
}

static void send_notification_voice()
{
    DictationSession* session = dictation_session_create(300, voice_callback, NULL);

    if (session == NULL)
    {
        active_voice_action_valid = false;
        active_voice_notification_id = 0;
        action_send_in_progress = false;
        vibes_double_pulse();
        if (action_menu != NULL)
        {
            action_menu_unfreeze(action_menu);
        }
        else if (!window_notification_data.menu_displayed)
        {
            window_notification_action_list_show();
        }
        return;
    }

    const DictationSessionStatus start_status = dictation_session_start(session);

    if (start_status != DictationSessionStatusSuccess)
    {
        active_voice_action_valid = false;
        active_voice_notification_id = 0;
        action_send_in_progress = false;
        vibes_double_pulse();
        if (action_menu != NULL)
        {
            action_menu_unfreeze(action_menu);
        }
        else if (!window_notification_data.menu_displayed)
        {
            window_notification_action_list_show();
        }
        dictation_session_destroy(session);
    }
}


void window_notification_action_list_receive_submenu(const uint8_t* data, const size_t data_size)
{
    if (data_size < 3)
    {
        return;
    }

    const uint8_t target_bucket = data[0];
    if (window_notification_data.currently_selected_bucket != target_bucket)
    {
        return;
    }

    const uint8_t menu_id = data[1];
    const uint8_t num_actions = data[2];
    size_t position = 3;
    uint8_t stored = 0;
    for (int i = 0; i < num_actions; i++)
    {
        size_t length = 0;
        while (position + length < data_size && data[position + length] != '\0')
        {
            length++;
        }
        if (position + length >= data_size)
        {
            break;
        }
        const size_t text_position = position;
        position += length + 1;
        if (position >= data_size)
        {
            break;
        }
        const bool voice = data[position++] == 1;
        if (stored < MAX_NOTIFICATION_ACTIONS)
        {
            const size_t copy = length < MAX_NOTIFICATION_ACTION_TEXT - 1 ? length : MAX_NOTIFICATION_ACTION_TEXT - 1;
            memcpy(window_notification_data.submenu_actions[stored].text, &data[text_position], copy);
            window_notification_data.submenu_actions[stored].text[copy] = '\0';
            window_notification_data.submenu_actions[stored].id = i;
            window_notification_data.submenu_actions[stored].voice = voice;
            stored++;
        }
    }
    window_notification_data.num_submenu_actions = stored;

    if (window_notification_data.menu_displayed)
    {
        window_notification_data.open_menu_on_success = menu_id;
    }
    else
    {
        window_notification_data.currently_displayed_menu_id = menu_id;
        window_notification_action_list_show();
    }
}

bool window_notification_action_list_handle_touch(const TouchEvent* event)
{
    return inline_action_layer != NULL && PBL_IF_ROUND_ELSE(round_actions_handle_touch(event), false);
}

uint8_t window_notification_action_list_pending_dismiss(void)
{
    // Dismiss is always action 0 of the main menu (see the phone's NotificationProcessor).
    return action_send_in_progress && sent_menu_id == 0 && sent_action_id == 0 ? sent_notification_id : 0;
}
