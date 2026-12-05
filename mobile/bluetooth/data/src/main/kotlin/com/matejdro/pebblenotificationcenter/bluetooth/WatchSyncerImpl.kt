@file:Suppress("CognitiveComplexMethod", "CyclomaticComplexMethod", "MagicNumber")

package com.matejdro.pebblenotificationcenter.bluetooth

import androidx.annotation.VisibleForTesting
import androidx.datastore.core.DataStore
import androidx.datastore.preferences.core.Preferences
import com.matejdro.bucketsync.BucketSyncRepository
import com.matejdro.bucketsync.BucketSyncRepository.Companion.MAX_BUCKET_ID
import com.matejdro.pebble.bluetooth.common.util.LimitingStringEncoder
import com.matejdro.pebble.bluetooth.common.util.fixPebbleIndentation
import com.matejdro.pebble.bluetooth.common.util.writeUByte
import com.matejdro.pebble.bluetooth.common.util.writeUInt
import com.matejdro.pebble.bluetooth.common.util.writeUShort
import com.matejdro.pebblenotificationcenter.bluetooth.images.NotificationImageStore
import com.matejdro.pebblenotificationcenter.notification.model.ParsedNotification
import com.matejdro.pebblenotificationcenter.notification.model.ProcessedNotification
import com.matejdro.pebblenotificationcenter.notification.model.SHADE_SECTION_CONVERSATION
import com.matejdro.pebblenotificationcenter.notification.model.SHADE_SECTION_SILENT
import com.matejdro.pebblenotificationcenter.notification.model.any
import com.matejdro.pebblenotificationcenter.rules.GlobalPreferenceKeys
import com.matejdro.pebblenotificationcenter.rules.RuleOption
import com.matejdro.pebblenotificationcenter.rules.keys.get
import dev.zacsweers.metro.AppScope
import dev.zacsweers.metro.ContributesBinding
import dev.zacsweers.metro.Inject
import dispatch.core.DefaultCoroutineScope
import kotlinx.coroutines.flow.debounce
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import logcat.logcat
import okio.Buffer
import kotlin.experimental.or
import kotlin.time.Duration.Companion.milliseconds

@Inject
@ContributesBinding(AppScope::class)
class WatchSyncerImpl(
   private val bucketSyncRepository: BucketSyncRepository,
   private val preferenceStore: DataStore<Preferences>,
   private val defaultScope: DefaultCoroutineScope,
   private val stockNotificationTransport: StockNotificationTransport = NoOpStockNotificationTransport,
   private val notificationImageStore: NotificationImageStore,
) : WatchSyncer {
   private val utf8Encoder = LimitingStringEncoder()
   private var maxWatchSyncBucketPayloadBytes = BASALT_SAFE_WATCH_SYNC_BUCKET_PAYLOAD_BYTES
   private val summaryCompleteByKey = java.util.concurrent.ConcurrentHashMap<String, Boolean>()

   override val stockNotificationActions = stockNotificationTransport.actions

   override suspend fun init() {
      init(enablePreferences = true)
   }

   @VisibleForTesting
   internal suspend fun init(enablePreferences: Boolean) {
      val reloadAllData = !bucketSyncRepository.init(
         BUCKET_DATA_VERSION.toInt(),
         dynamicPool = 2..MAX_BUCKET_ID
      )
      if (reloadAllData) {
         logcat { "Got different protocol version, resetting all data" }
      }

      if (enablePreferences) {
         syncPreferences()
         syncStockTransportEnabled()
      }
   }

   override fun updateWatchPayloadLimits(watchBufferSize: Int) {
      if (watchBufferSize <= 0) {
         return
      }

      val newLimit = (watchBufferSize - WATCH_SYNC_PACKET_OVERHEAD_RESERVE_BYTES)
         .coerceAtLeast(BASALT_SAFE_WATCH_SYNC_BUCKET_PAYLOAD_BYTES)
         .coerceAtMost(BucketSyncRepository.MAX_BUCKET_SIZE_BYTES)
      if (newLimit != maxWatchSyncBucketPayloadBytes) {
         // Summaries already encoded for the old limit must be encoded again by the next resync.
         mirrorGeneration++
      }
      maxWatchSyncBucketPayloadBytes = newLimit
      logcat { "Watch summary payload limit: $maxWatchSyncBucketPayloadBytes bytes (buffer=$watchBufferSize)" }
   }

   // Magic numbers are a whole point of this function (protocol constants).
   // Use is not required for memory-only Buffer
   @Suppress("MagicNumber", "MissingUseCall")
   override suspend fun syncNotification(notification: ProcessedNotification, preferences: Preferences): Int {
      val buffer = Buffer()

      val notificationData = notification.systemData
      logcat { "Syncing notification ${notificationData.key} ${notificationData.title}" }

      val epochSecond = notificationData.timestamp.epochSecond
      val watchTitle = notificationData.watchTitle()
      val watchBody = notificationData.watchBody(watchTitle)
      buffer.writeUInt(epochSecond.toUInt())
      buffer.writeUByte(notificationData.pebbleOsIconId().toUByte())
      buffer.writeUByte(notificationData.pebbleOsColorId().toUByte())
      // Attached photo: its shape, so the watch can reserve the band before the pixels arrive, and a tag that
      // changes with the photo. Both 0 when there is none.
      val image = notificationImageStore.prepare(notificationData)
      buffer.writeUByte((image?.aspect ?: 0).toUByte())
      buffer.writeUByte((image?.tag ?: 0).toUByte())
      // Where the phone shows it (section, Android 16 category) and which app stack it belongs to.
      buffer.writeUByte(((notificationData.shadeSection and 0x03) or (notificationData.shadeCategory shl 2)).toUByte())
      buffer.writeUByte(notificationData.groupKey?.let { (it.hashCode() and 0xFF).coerceAtLeast(1) }?.toUByte() ?: 0u)

      buffer.write(
         utf8Encoder.encodeSizeLimited(
            notificationData.title.replaceUnsupportedPebbleEmoji(),
            MAX_APP_NAME_TEXT_LENGTH,
            true
         ).encodedString
      )
      buffer.writeUByte(0u)
      buffer.write(
         utf8Encoder.encodeSizeLimited(
            watchTitle.replaceUnsupportedPebbleEmoji(),
            MAX_TITLE_TEXT_LENGTH,
            true
         ).encodedString
      )
      buffer.writeUByte(0u)
      val maxBucketPayloadBytes = maxWatchSyncBucketPayloadBytes
      val leftoverSize = maxBucketPayloadBytes - buffer.size.toInt()
      val watchText = watchBody.replaceUnsupportedPebbleEmoji().fixPebbleIndentation()
      var summaryComplete = watchText.isEmpty()
      if (leftoverSize > 0) {
         val encoded = utf8Encoder.encodeSizeLimited(watchText, leftoverSize, true)
         buffer.write(encoded.encodedString)
         summaryComplete = !encoded.wasTrimmed
      }
      summaryCompleteByKey[notificationData.key] = summaryComplete
      require(buffer.size <= maxBucketPayloadBytes) {
         "watch sync bucket summary (${buffer.size}) must fit configured watch packet payload"
      }

      val flags: UByte = getNotificationFlags(notification, preferences)

      val id = bucketSyncRepository.updateBucketDynamic(
         notificationData.key,
         buffer.readByteArray(),
         sortKey = sortKey(notificationData, epochSecond),
         flags = flags
      )

      if (preferenceStore.data.first()[GlobalPreferenceKeys.stockPebbleOsNotifications]) {
         stockNotificationTransport.upsert(notification.copy(bucketId = id), preferences)
      }

      logcat { "Synced" }

      return id
   }

   /**
    * Newest first. With sections on, ordered by section first (Conversations, Notifications, Silent and its
    * categories) like the phone's shade, so the watch receives and lists them top to bottom in that order.
    */
   private suspend fun sortKey(notification: ParsedNotification, epochSecond: Long): Long {
      if (!preferenceStore.data.first()[GlobalPreferenceKeys.watchGroupSections]) {
         return -epochSecond
      }
      val sectionRank = when (notification.shadeSection) {
         SHADE_SECTION_CONVERSATION -> 0L
         SHADE_SECTION_SILENT -> 2L
         else -> 1L
      }
      return sectionRank * SECTION_SORT_STEP + notification.shadeCategory * CATEGORY_SORT_STEP - epochSecond
   }

   override fun invalidateEncodings() {
      mirrorGeneration++
   }

   @Suppress("MagicNumber") // Protocol constants
   private fun getNotificationFlags(notification: ProcessedNotification, preferences: Preferences): UByte {
      var flags: UByte = 0u

      if (notification.unread) {
         flags = flags or 0x01u
      }

      if (notification.paused.any) {
         flags = flags or 0x02u
      }

      if (notification.vibrated && preferences[RuleOption.periodicVibration]) {
         flags = flags or 0x04u
      }

      // The summary already contains the whole text: the watch can show the card in its final form right away
      // instead of leaving room for the rest of the message.
      if (summaryCompleteByKey[notification.systemData.key] == true) {
         flags = flags or 0x08u
      }

      return flags
   }

   @Volatile
   override var mirrorGeneration: Int = 0
      private set

   override suspend fun syncedNotificationKeys(): Set<String> = bucketSyncRepository.getDynamicUpstreamIds().toSet()

   override suspend fun clearAllNotifications() {
      mirrorGeneration++
      summaryCompleteByKey.clear()
      notificationImageStore.forgetAll()
      bucketSyncRepository.clearAllDynamic()
      stockNotificationTransport.deleteAll()
   }

   override suspend fun clearNotification(key: String) {
      summaryCompleteByKey.remove(key)
      notificationImageStore.forget(key)
      bucketSyncRepository.deleteBucketDynamic(key)
      stockNotificationTransport.delete(key)
      logcat { "Deleting Notification $key from the store" }
   }

   override suspend fun prepareNotificationReadStatus(notification: ProcessedNotification, preferences: Preferences) {
      bucketSyncRepository.updateBucketFlagsSilently(
         id = notification.bucketId.toUByte(),
         flags = getNotificationFlags(notification, preferences)
      )
   }

   @Suppress("MissingUseCall") // Buffer does not need to be closed
   private fun syncPreferences() {
      defaultScope.launch {
         preferenceStore.data.debounce(50.milliseconds).collect { preferences ->
            var flags: Byte = 0
            if (preferences[GlobalPreferenceKeys.muteWatch]) {
               flags = flags or 0x01
            }
            if (preferences[GlobalPreferenceKeys.mutePhone]) {
               flags = flags or 0x02
            }
            if (preferences[GlobalPreferenceKeys.deferNewNotificationsWhileInteracting]) {
               flags = flags or 0x04
            }

            val autoClose = preferences[GlobalPreferenceKeys.autoCloseSeconds]
            val interactionTimeout = preferences[GlobalPreferenceKeys.newNotificationInteractionTimeoutSeconds]

            val buffer = Buffer()

            buffer.writeByte(flags.toInt())
            buffer.writeUShort(autoClose.toUShort())
            buffer.writeUShort(interactionTimeout.toUShort())
            buffer.writeByte(preferences[GlobalPreferenceKeys.watchTextSize].coerceIn(0, 2))
            buffer.writeByte(if (preferences[GlobalPreferenceKeys.watchSenderBold]) 1 else 0)
            buffer.writeByte(if (preferences[GlobalPreferenceKeys.watchMessageBold]) 1 else 0)
            buffer.writeByte(preferences[GlobalPreferenceKeys.watchTheme].coerceIn(0, 2))
            buffer.writeByte(if (preferences[GlobalPreferenceKeys.watchGroupSections]) 1 else 0)
            buffer.writeByte(if (preferences[GlobalPreferenceKeys.watchStackApps]) 1 else 0)
            buffer.writeByte(
               if (preferences[GlobalPreferenceKeys.waitForLook]) {
                  preferences[GlobalPreferenceKeys.waitForLookSeconds].coerceIn(1, 255)
               } else {
                  0
               }
            )

            bucketSyncRepository.updateBucket(
               1u,
               buffer.readByteArray()
            )
         }
      }
   }

   private fun syncStockTransportEnabled() {
      defaultScope.launch {
         preferenceStore.data.collect { preferences ->
            stockNotificationTransport.setEnabled(preferences[GlobalPreferenceKeys.stockPebbleOsNotifications])
         }
      }
   }
}

private const val BASALT_SAFE_WATCH_SYNC_BUCKET_PAYLOAD_BYTES = 100
private const val WATCH_SYNC_PACKET_OVERHEAD_RESERVE_BYTES = 32
private const val MAX_APP_NAME_TEXT_LENGTH = 24
private const val MAX_TITLE_TEXT_LENGTH = 40

internal fun ParsedNotification.watchTitle(): String {
   return subtitle.ifBlank {
      // A short first line may be a sender header. A paragraph is message content and must remain in the body.
      body.lineSequence().firstOrNull().orEmpty()
         .takeIf { body.contains('\n') && it.length <= MAX_TITLE_TEXT_LENGTH }
         ?: title
   }
}

/**
 * Body text as shown on the watch card. Both the synced summary and the full details are built from this, so the
 * summary is always an exact beginning of the full text and nothing shifts when the full text arrives.
 */
internal fun ParsedNotification.watchBody(watchTitle: String = watchTitle()): String {
   if (subtitle.isNotBlank()) {
      return body.removeSenderPrefix(subtitle)
   }

   val lines = body.lineSequence().toList()
   if (!body.contains('\n') || lines.firstOrNull() != watchTitle) {
      return body.removeSenderPrefix(watchTitle)
   }

   return lines.drop(1).joinToString("\n").removeSenderPrefix(watchTitle)
}

private fun String.removeSenderPrefix(sender: String): String {
   if (sender.isBlank()) {
      return this
   }

   return when {
      startsWith("$sender: ") -> removePrefix("$sender: ")
      startsWith("$sender\n") -> removePrefix("$sender\n")
      else -> this
   }
}

internal fun ParsedNotification.pebbleOsIconId(): Int {
   val pkg = this.pkg.lowercase()
   val app = title.lowercase()
   return when {
      // Apps with their own icon in current PebbleOS (or, for the AI assistants, a stock pictogram that fits:
      // Claude's starburst as the sun, ChatGPT's rosette as the gear).
      "anthropic" in pkg || app == "claude" -> 57
      "openai" in pkg || "chatgpt" in app -> 58
      "bsky" in pkg || "bluesky" in app -> 47
      "barcelona" in pkg || app == "threads" -> 54
      "beeper" in pkg || "beeper" in app -> 46
      "im.vector" in pkg || app == "element" -> 49
      "duolingo" in pkg || "duolingo" in app -> 48
      "ebay" in pkg || app == "ebay" -> 56
      "homeassistant" in pkg || "home assistant" in app -> 50
      "valvesoftware" in pkg || app == "steam" -> 51
      "foursquare.robin" in pkg || app == "swarm" -> 52
      "tplink" in pkg || "tapo" in app -> 53
      "ubnt" in pkg || "unifi" in pkg || "unifi" in app -> 55
      "airmail" in pkg || "airmail" in app -> 45
      "gmail" in pkg || "google.android.gm" in pkg || "gmail" in app -> 1
      "whatsapp" in pkg || "whatsapp" in app -> 2
      "telegram" in pkg || "telegram" in app -> 6
      "discord" in pkg || "discord" in app -> 35
      "teams" in pkg || "teams" in app -> 36
      "google.android.apps.dynamite" in pkg || "google chat" in app -> 37
      "signal" in pkg || "signal" in app -> 38
      "reddit" in pkg || "reddit" in app -> 39
      "youtube" in pkg || "youtube" in app -> 40
      "zoom" in pkg || "zoom" in app -> 41
      "twitch" in pkg || "twitch" in app -> 42
      "google.android.apps.tasks" in pkg || "google tasks" in app || app == "tasks" -> 43
      "teslamotors" in pkg || "tesla" in pkg || "tesla" in app -> 44
      "google.android.apps.docs" in pkg || "drive" in pkg || "google drive" in app ||
         app == "drive" -> 8
      "messenger" in pkg || "orca" in pkg || "messenger" in app -> 3
      "facebook" in pkg || "katana" in pkg || app == "facebook" -> 4
      "twitter" in pkg || "x.android" in pkg || app == "x" || "twitter" in app -> 5
      "hangouts" in pkg || "hangouts" in app -> 7
      "inbox" in pkg || app == "inbox" -> 8
      "google.android.apps.messaging" in pkg || "google messages" in app -> 19
      "sms" in pkg || "mms" in pkg || "messaging" in pkg || "messages" in pkg || app == "messages" -> 9
      "outlook" in pkg || "outlook" in app -> 20
      "mail" in pkg || "email" in pkg || "mail" in app -> 10
      "phone" in pkg || "dialer" in pkg || app == "phone" -> 11
      "instagram" in pkg || "instagram" in app -> 12
      "slack" in pkg || "tinyspeck" in pkg || "slack" in app -> 13
      "linkedin" in pkg || "linkedin" in app -> 14
      "amazon" in pkg || "amazon" in app -> 15
      "maps" in pkg || "waze" in pkg || app == "maps" || "google maps" in app -> 16
      "photos" in pkg || app == "photos" || "google photos" in app -> 17
      "calendar" in pkg || "calendar" in app -> 18
      "skype" in pkg || "skype" in app -> 21
      "snapchat" in pkg || "snapchat" in app -> 22
      "line" in pkg || app == "line" -> 23
      "wechat" in pkg || "tencent.mm" in pkg || "wechat" in app -> 24
      "kik" in pkg || app == "kik" -> 25
      "viber" in pkg || "viber" in app -> 26
      "kakao" in pkg || "kakao" in app -> 27
      "blackberry" in pkg || "bbm" in pkg || "blackberry" in app || app == "bbm" -> 28
      "yahoo" in pkg || "yahoo" in app -> 29
      "weather" in pkg || "weather" in app -> 30
      "spotify" in pkg || "music" in pkg || "spotify" in app || "music" in app -> 31
      "uber" in pkg || "doordash" in pkg || "lyft" in pkg || "maps" in app || "delivery" in app -> 32
      "reminder" in pkg || "todo" in pkg || "tasks" in pkg || "reminder" in app || "tasks" in app -> 33
      // No stock icon of their own: the closest PebbleOS pictogram for what they are.
      "netflix" in pkg || "disney" in pkg || "hulu" in pkg || "hbo" in pkg || "plexapp" in pkg ||
         "crunchyroll" in pkg || app == "netflix" -> 70
      ".tv" in pkg || app.endsWith(" tv") -> 59
      "strava" in pkg || "fitbit" in pkg || "garmin" in pkg || "nike" in pkg || "peloton" in pkg ||
         "runkeeper" in pkg || "strava" in app || "fitness" in app -> 60
      "venmo" in pkg || "paypal" in pkg || "squareup.cash" in pkg || "chase" in pkg || "wellsfargo" in pkg ||
         "capitalone" in pkg || "bankofamerica" in pkg || "bank" in app || "venmo" in app -> 61
      "airbnb" in pkg || "com.booking" in pkg || "expedia" in pkg || "hotel" in pkg || "marriott" in pkg ||
         "hilton" in pkg || "airbnb" in app -> 62
      "flighty" in pkg || "united.mobile" in pkg || "delta.mobile" in pkg || "southwestairlines" in pkg ||
         "alaskaairlines" in pkg || "com.aa.android" in pkg || "flight" in app || "airlines" in app -> 63
      "opentable" in pkg || "resy" in pkg || "yelp" in pkg || "opentable" in app -> 64
      "news" in pkg || "nytimes" in pkg || "substack" in pkg || "news" in app -> 65
      "robinhood" in pkg || "coinbase" in pkg || "webull" in pkg || "fidelity" in pkg || "schwab" in pkg ||
         "etrade" in pkg || "stocks" in app || "robinhood" in app -> 66
      "dexcom" in pkg || "freestyle" in pkg || "libre" in pkg || "glucose" in app -> 67
      "espn" in pkg || "thescore" in pkg || "sports" in pkg || "espn" in app || "sports" in app -> 68
      "podcast" in pkg || "pocketcasts" in pkg || "audible" in pkg || "podcast" in app || "radio" in app -> 69
      "tachyon" in pkg || "facetime" in app || app == "meet" || "google meet" in app -> 71
      else -> 0
   }
}

private fun ParsedNotification.pebbleOsColorId(): Int {
   val pkg = this.pkg.lowercase()
   val app = title.lowercase()
   return when {
      "anthropic" in pkg || app == "claude" || "swarm" in app || "foursquare.robin" in pkg -> 14
      "openai" in pkg || "chatgpt" in app || "im.vector" in pkg || app == "element" -> 13
      "barcelona" in pkg || app == "threads" -> 16
      "bsky" in pkg || "bluesky" in app || "homeassistant" in pkg || "tplink" in pkg -> 5
      "beeper" in pkg || "beeper" in app -> 11
      "duolingo" in pkg || "duolingo" in app -> 2
      "ebay" in pkg || "ubnt" in pkg || "unifi" in pkg || "airmail" in pkg -> 3
      "valvesoftware" in pkg || app == "steam" -> 4
      "gmail" in pkg || "google.android.gm" in pkg || "youtube" in pkg || "tesla" in pkg ||
         "gmail" in app || "youtube" in app || "tesla" in app -> 1
      "whatsapp" in pkg || "hangouts" in pkg || "kik" in pkg || "line" in pkg ||
         "whatsapp" in app || "hangouts" in app || app == "kik" || app == "line" -> 2
      "messenger" in pkg || "telegram" in pkg || "inbox" in pkg || "outlook" in pkg ||
         "maps" in pkg || "photos" in pkg || "signal" in pkg || "zoom" in pkg ||
         "google.android.apps.docs" in pkg || "drive" in pkg ||
         "messenger" in app || "telegram" in app || "outlook" in app || "maps" in app || "signal" in app ||
         "zoom" in app || "google drive" in app || app == "drive" ||
         "photos" in app -> 3
      "facebook" in pkg || app == "facebook" -> 4
      "twitter" in pkg || app == "x" || "twitter" in app -> 5
      "sms" in pkg || "messaging" in pkg || "messages" in pkg || app == "messages" -> 6
      "phone" in pkg || "dialer" in pkg || app == "phone" -> 7
      "instagram" in pkg || "linkedin" in pkg || "skype" in pkg ||
         "instagram" in app || "linkedin" in app || "skype" in app -> 8
      "slack" in pkg || "tinyspeck" in pkg || "reminder" in pkg || "tasks" in pkg ||
         "slack" in app || "reminder" in app || "tasks" in app -> 9
      "amazon" in pkg || "snapchat" in pkg || "yahoo" in pkg ||
         "amazon" in app || "snapchat" in app || "yahoo" in app -> 10
      "viber" in pkg || "wechat" in pkg || "viber" in app || "wechat" in app -> 11
      "teams" in pkg || "discord" in pkg || "twitch" in pkg ||
         "teams" in app || "discord" in app || "twitch" in app -> 12
      "calendar" in pkg || "weather" in pkg || "calendar" in app || "weather" in app -> 13
      "reddit" in pkg || "doordash" in pkg || "uber" in pkg || "lyft" in pkg ||
         "reddit" in app || "delivery" in app || "uber" in app || "lyft" in app -> 14
      "kakao" in pkg || "kakao" in app -> 15
      "blackberry" in pkg || "bbm" in pkg || "blackberry" in app || app == "bbm" -> 16
      else -> 0
   }
}

private const val SECTION_SORT_STEP = 100_000_000_000L
private const val CATEGORY_SORT_STEP = 10_000_000_000L
