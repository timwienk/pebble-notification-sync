package com.matejdro.pebblenotificationcenter.rules

import com.matejdro.pebblenotificationcenter.rules.keys.BooleanPreferenceKeyWithDefault
import com.matejdro.pebblenotificationcenter.rules.keys.IntPreferenceKeyWithDefault
import com.matejdro.pebblenotificationcenter.rules.keys.StringListPreferenceKeyWithDefault

object GlobalPreferenceKeys {
   val muteWatch = BooleanPreferenceKeyWithDefault("mute_watch", false)
   val mutePhone = BooleanPreferenceKeyWithDefault("mute_phone", false)
   val skipNotificationsWhenPhoneUnlocked = BooleanPreferenceKeyWithDefault(
      "skip_notifications_when_phone_unlocked",
      false
   )
   val waitForWatchfaceBeforeOpening = BooleanPreferenceKeyWithDefault(
      "wait_for_watchface_before_opening",
      false
   )
   val stockPebbleOsNotifications = BooleanPreferenceKeyWithDefault(
      "stock_pebble_os_notifications",
      false
   )
   val deferNewNotificationsWhileInteracting = BooleanPreferenceKeyWithDefault(
      "defer_new_notifications_while_interacting",
      true
   )
   // v2: Reply, Dismiss, Mark as read, Open on phone first; pause and silence actions removed.
   val actionOrder = StringListPreferenceKeyWithDefault("action_order_v2", emptyList())

   val autoCloseSeconds = IntPreferenceKeyWithDefault("auto_close", 600)
   val newNotificationInteractionTimeoutSeconds = IntPreferenceKeyWithDefault(
      "new_notification_interaction_timeout",
      10
   )
   /**
    * A notification that opens the watchapp waits with only its banner showing until the user flicks the wrist, taps
    * or presses a button; unseen after [waitForLookSeconds], the app closes and leaves it unread.
    */
   val waitForLook = BooleanPreferenceKeyWithDefault("wait_for_look", false)
   val waitForLookSeconds = IntPreferenceKeyWithDefault("wait_for_look_seconds", 8)
   val showMessagingStyleChronologically = BooleanPreferenceKeyWithDefault("show_messaging_style_chronologically", false)

   /** Notification text size on the watch: 0 = small, 1 = default, 2 = large. */
   val watchTextSize = IntPreferenceKeyWithDefault("watch_text_size", 1)

   /** Sender name and message text weights on the watch. Bold for both is how PebbleOS draws them. */
   val watchSenderBold = BooleanPreferenceKeyWithDefault("watch_sender_bold", true)
   val watchMessageBold = BooleanPreferenceKeyWithDefault("watch_message_bold", true)

   /** White text on black on the watch, like PebbleOS dark mode. */
   /** Watch colours: [WATCH_THEME_LIGHT], [WATCH_THEME_DARK] or [WATCH_THEME_MATCH_WATCH] (follow PebbleOS Dark Mode). */
   val watchTheme = IntPreferenceKeyWithDefault("watch_theme", WATCH_THEME_MATCH_WATCH)

   /** Watch list in the phone's sections (Conversations, Notifications, Silent) with headers. */
   val watchGroupSections = BooleanPreferenceKeyWithDefault("watch_group_sections", true)

   /** Notifications the phone stacks together (same app group) fold into one row on the watch. */
   val watchStackApps = BooleanPreferenceKeyWithDefault("watch_stack_apps", true)

   /** Android 16 categories on the watch: off leaves that category off the watch. */
   val watchShowSuggested = BooleanPreferenceKeyWithDefault("watch_show_suggested", true)
   val watchShowPromotions = BooleanPreferenceKeyWithDefault("watch_show_promotions", true)
   val watchShowNews = BooleanPreferenceKeyWithDefault("watch_show_news", true)
   val watchShowSocial = BooleanPreferenceKeyWithDefault("watch_show_social", true)

   /**
    * When off, the watchapp never buzzes or opens by itself: it is only a mirror of the shade, e.g. alongside
    * PebbleOS's own notifications from the Pebble app.
    */
   val popUpOnWatch = BooleanPreferenceKeyWithDefault("pop_up_on_watch", true)

   val notifyOnReconnect = BooleanPreferenceKeyWithDefault("notify_on_reconnect", true)
}

const val WATCH_THEME_LIGHT = 0
const val WATCH_THEME_DARK = 1
const val WATCH_THEME_MATCH_WATCH = 2
