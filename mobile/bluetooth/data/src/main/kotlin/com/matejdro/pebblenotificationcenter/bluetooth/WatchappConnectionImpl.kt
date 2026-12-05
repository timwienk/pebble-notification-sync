package com.matejdro.pebblenotificationcenter.bluetooth

import androidx.datastore.core.DataStore
import androidx.datastore.preferences.core.Preferences
import androidx.datastore.preferences.core.edit
import com.matejdro.bucketsync.BucketSyncWatchLoop
import com.matejdro.pebble.bluetooth.WatchMetadata
import com.matejdro.pebble.bluetooth.common.PacketQueue
import com.matejdro.pebble.bluetooth.common.WatchAppConnection
import com.matejdro.pebble.bluetooth.common.di.WatchappConnectionGraph
import com.matejdro.pebble.bluetooth.common.di.WatchappConnectionScope
import com.matejdro.pebble.bluetooth.common.util.requireUint
import com.matejdro.pebble.bluetooth.common.util.writeUShort
import com.matejdro.pebblenotificationcenter.bluetooth.images.NotificationImageServer
import com.matejdro.pebblenotificationcenter.notification.ActionHandler
import com.matejdro.pebblenotificationcenter.notification.NotificationRepository
import com.matejdro.pebblenotificationcenter.notification.NotificationServiceController
import com.matejdro.pebblenotificationcenter.notification.SubmenuActionHandler
import com.matejdro.pebblenotificationcenter.rules.GlobalPreferenceKeys
import com.matejdro.pebblenotificationcenter.rules.keys.get
import com.matejdro.pebblenotificationcenter.rules.keys.set
import dev.zacsweers.metro.AppScope
import dev.zacsweers.metro.ContributesBinding
import dev.zacsweers.metro.Inject
import io.rebble.pebblekit2.common.model.PebbleDictionary
import io.rebble.pebblekit2.common.model.PebbleDictionaryItem
import io.rebble.pebblekit2.common.model.PebbleDictionaryItem.UInt16
import io.rebble.pebblekit2.common.model.PebbleDictionaryItem.UInt8
import io.rebble.pebblekit2.common.model.ReceiveResult
import io.rebble.pebblekit2.common.model.WatchIdentifier
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import logcat.logcat
import okio.Buffer
import kotlin.time.Duration.Companion.seconds

@Inject
@ContributesBinding(WatchappConnectionScope::class)
@Suppress("MagicNumber") // Packet processing involves a lot of numbers, it would be less readable to make consts
class WatchappConnectionImpl(
   private val coroutineScope: CoroutineScope,
   private val watchappOpenController: WatchappOpenController,
   private val packetQueue: PacketQueue,
   private val bucketSyncWatchLoop: BucketSyncWatchLoop,
   private val notificationDetailsPusher: NotificationDetailsPusher,
   private val actionHandler: ActionHandler,
   private val submenuActionHandler: SubmenuActionHandler,
   private val notificationServiceController: NotificationServiceController,
   private val watchSyncer: WatchSyncer,
   private val notificationRepository: NotificationRepository,
   private val watch: WatchIdentifier,
   private val preferenceStore: DataStore<Preferences>,
   private val watchMetadata: WatchMetadata,
   private val notificationImageServer: NotificationImageServer,
) : WatchAppConnection {

   private var welcomeJob: Job? = null
   private var reInitRequestJob: Job? = null
   private var lastWelcomeData: String? = null

   init {
      coroutineScope.launch {
         packetQueue.runQueue()
      }

      sendReinitRequestAfterAWhile()
   }

   override suspend fun onPacketReceived(data: PebbleDictionary): ReceiveResult {
      val id = (data.get(0u) as PebbleDictionaryItem.UInt32?)?.value
      logcat { "Received packet ${id ?: "null"}" }

      return when (id) {
         0u -> {
            processWatchWelcomePacket(data)
         }

         4u -> {
            if ((data[3u] as? PebbleDictionaryItem.UInt32)?.value == 1u) {
               // Watch already has the details (prefetched) and only reports that the user read it.
               notificationRepository.markAsRead(data.requireUint(1u).toInt())
               return ReceiveResult.Ack
            }
            if (watchMetadata.watchBufferSize <= 0) {
               // This connection never got the watch's hello (the phone app restarted while the watch app stayed
               // open). Ask for it now instead of leaving the watch waiting on details that never come.
               requestReinitNow()
            } else {
               // Key 2 marks a speculative prefetch: the user has not opened this notification yet, so it must
               // not be marked as read and must not consume the pending vibration.
               val prefetch = (data[2u] as? PebbleDictionaryItem.UInt32)?.value == 1u
               notificationDetailsPusher.pushNotificationDetails(
                  bucketId = data.requireUint(1u).toInt(),
                  maxPacketSize = watchMetadata.watchBufferSize,
                  colorWatch = watchMetadata.colorWatch,
                  prefetch = prefetch,
               )
            }

            ReceiveResult.Ack
         }

         6u -> {
            processActionPacket(data)
         }

         8u -> {
            watchappOpenController.closeWatchappToTheLastApp(watch)
            ReceiveResult.Ack
         }

         10u -> {
            processSettingSetPacket(data)
         }

         18u -> {
            logWatchTiming(data)
            ReceiveResult.Ack
         }

         16u -> {
            // The watch brought a card with a photo on screen and wants its pixels at the size of the band.
            notificationImageServer.onImageRequested(
               bucketId = data.requireUint(1u).toInt(),
               width = data.requireUint(2u).toInt(),
               height = data.requireUint(3u).toInt(),
            )
            ReceiveResult.Ack
         }

         else -> {
            logcat { "Unknown packet ID. Nacking..." }
            ReceiveResult.Nack
         }
      }
   }

   /** The watch's own startup timing (packet 18), so Save logs shows where a slow open spent its time. */
   private fun logWatchTiming(data: PebbleDictionary) {
      val bytes = (data[1u] as? PebbleDictionaryItem.Bytes)?.value ?: return
      val names = listOf("hello sent", "hello delivered", "phone answered", "live", "first row", "first details")
      val marks = names.mapIndexedNotNull { index, name ->
         if (index * 2 + 1 >= bytes.size) return@mapIndexedNotNull null
         val value = (bytes[index * 2].toInt() and 0xFF) or ((bytes[index * 2 + 1].toInt() and 0xFF) shl 8)
         "$name=" + if (value == 0xFFFF) "never" else "${value}ms"
      }
      val attempts = (data[2u] as? PebbleDictionaryItem.UInt32)?.value
      val failures = (data[3u] as? PebbleDictionaryItem.UInt32)?.value
      val lastFailure = (data[4u] as? PebbleDictionaryItem.UInt32)?.value
      logcat {
         "Watch startup timing (since the app started on the watch): ${marks.joinToString()}; " +
            "hello attempts=$attempts, failed=$failures, last failure code=$lastFailure; " +
            "phone saw the hello ${helloReceivedAt?.let { System.currentTimeMillis() - it }?.let { "${it}ms ago" }}"
      }
   }

   private var helloReceivedAt: Long? = null

   private fun processWatchWelcomePacket(data: PebbleDictionary): ReceiveResult {
      helloReceivedAt = System.currentTimeMillis()
      // ACK the inbound hello before doing listener recovery or waiting for outbound transfers.
      if (welcomeJob?.isActive == true && data.fingerprint() == lastWelcomeData) {
         // The watch repeated the same hello while the answer is still on its way (slow link). Restarting would
         // throw that answer away and could keep the watch waiting forever.
         logcat { "Repeated hello while answering; keeping the current answer" }
         return ReceiveResult.Ack
      }
      lastWelcomeData = data.fingerprint()
      welcomeJob?.cancel()
      welcomeJob = coroutineScope.launch {
         try {
            initializeWatchConnection(data)
         } catch (e: CancellationException) {
            throw e
         } catch (e: Exception) {
            logcat { "Watch initialization failed; the watch will retry its hello: $e" }
            sendReinitRequestAfterAWhile()
         }
      }
      return ReceiveResult.Ack
   }

   private suspend fun initializeWatchConnection(data: PebbleDictionary) {
      reInitRequestJob?.cancel()

      val watchProtocolVersion = data.requireUint(1u)
      if (watchProtocolVersion != PROTOCOL_VERSION.toUInt()) {
         logcat { "Mismatch protocol version $watchProtocolVersion" }
         packetQueue.sendPacket(
            mapOf(
               0u to PebbleDictionaryItem.UInt8(1u),
               1u to PebbleDictionaryItem.UInt16(PROTOCOL_VERSION)
            )
         )
         return
      }

      val watchVersion = data.requireUint(2u).toUShort()
      watchMetadata.watchBufferSize = data.requireUint(3u).toInt()
      data[5u]
         ?.let { it as? PebbleDictionaryItem.UInt32 }
         ?.let {
            watchMetadata.screenWidth = it.value.toInt()
         }
      data[6u]
         ?.let { it as? PebbleDictionaryItem.UInt32 }
         ?.let {
            watchMetadata.screenHeight = it.value.toInt()
         }

      watchMetadata.maxBodyTextBytes = (data[8u] as? PebbleDictionaryItem.UInt32)?.value
         ?.toInt()?.coerceIn(1_200, 8_192) ?: 3_470

      val activeBuckets = data[7u]
         ?.let { it as? PebbleDictionaryItem.Bytes }
         ?.value
         ?.map { it.toUByte() }
         .orEmpty()

      logcat { "Watch data: version=$watchVersion, buffer size=${watchMetadata.watchBufferSize}" }

      val flags = data.requireUint(4u)
      watchMetadata.colorWatch = (flags and 0x01u) != 0u
      watchMetadata.inlineNotificationImages = (flags and 0x02u) != 0u

      watchSyncer.updateWatchPayloadLimits(watchMetadata.watchBufferSize)
      var listenerRetryDelay = 1.seconds
      while (!notificationServiceController.resyncActiveNotificationsNow()) {
         // Missing access is not an empty notification shade. Keep retrying without publishing a false empty list.
         packetQueue.sendPacket(mapOf(0u to UInt8(17u)))
         delay(listenerRetryDelay)
         listenerRetryDelay = (listenerRetryDelay * 2).coerceAtMost(10.seconds)
      }
      logcat { "Notifications re-read ${helloReceivedAt?.let { System.currentTimeMillis() - it }}ms after the hello" }
      val resyncedLiveNotifications = true
      val phoneLaunchNotificationBucket =
         watchappOpenController.getNextWatchappOpenNotificationBucket().takeIf { resyncedLiveNotifications }

      bucketSyncWatchLoop.sendFirstPacketAndStartLoop(
         mapOfNotNull(
            0u to UInt8(1u),
            1u to UInt16(PROTOCOL_VERSION),
            (3u to UInt8(1u)).takeIf { watchappOpenController.isNextWatchappOpenForAutoSync() },
            phoneLaunchNotificationBucket?.let { 4u to UInt8(it) },
            (5u to UInt8(1u)).takeIf { watchappOpenController.isNextWatchappOpenForMirrorReset() },
         ),
         watchVersion,
         watchMetadata.watchBufferSize,
         onBucketsChanged = { pushVibration() },
         currentlyActiveBuckets = activeBuckets,
      )
      preloadInitialNotificationDetails(phoneLaunchNotificationBucket)

      return
   }

   private suspend fun preloadInitialNotificationDetails(phoneLaunchNotificationBucket: Int?) {
      if (watchMetadata.watchBufferSize <= 0) {
         return
      }

      if (phoneLaunchNotificationBucket != null) {
         notificationDetailsPusher.preloadOpenedNotificationDetails(
            bucketId = phoneLaunchNotificationBucket,
            maxPacketSize = watchMetadata.watchBufferSize,
            colorWatch = watchMetadata.colorWatch,
            // Waiting for a look, the watch reports the read itself once the notification is revealed.
            markAsRead = !preferenceStore.data.first()[GlobalPreferenceKeys.waitForLook],
         )
      }

      notificationRepository.getAllActiveNotifications()
         .asSequence()
         .sortedByDescending { it.systemData.timestamp }
         .map { it.bucketId }
         .filter { it > 0 && it != phoneLaunchNotificationBucket }
         .take(INITIAL_DETAIL_PRELOAD_COUNT)
         .forEach { bucketId ->
            notificationDetailsPusher.preloadNotificationDetails(
               bucketId = bucketId,
               maxPacketSize = watchMetadata.watchBufferSize,
               colorWatch = watchMetadata.colorWatch
            )
         }
   }

   private suspend fun processActionPacket(data: PebbleDictionary): ReceiveResult {
      val menuId = (data[3u] as? PebbleDictionaryItem.UInt32)?.value ?: 0u
      val success = if (menuId == 0u) {
         actionHandler.handleAction(
            notificationId = data.requireUint(1u).toInt(),
            actionIndex = data.requireUint(2u).toInt()
         )
      } else {
         val submenuType = SubmenuType.entries.elementAtOrNull(menuId.toInt() - 1)
         if (submenuType == null) {
            logcat { "Submenu type ${menuId.toInt() - 1} not found" }
            return ReceiveResult.Nack
         }
         submenuActionHandler.handleSubmenuAction(
            data.requireUint(1u).toUByte(),
            submenuType,
            data.requireUint(2u).toInt(),
            (data[4u] as PebbleDictionaryItem.Text?)?.value,
         )
      }
      logcat { "Action handling success: $success" }

      return if (success) ReceiveResult.Ack else ReceiveResult.Nack
   }

   private suspend fun processSettingSetPacket(data: PebbleDictionary): ReceiveResult {
      val preference = when (val settingId = data.requireUint(1u)) {
         0u -> GlobalPreferenceKeys.muteWatch
         1u -> GlobalPreferenceKeys.mutePhone
         else -> {
            logcat { "Unknown setting $settingId" }
            return ReceiveResult.Nack
         }
      }

      val value = data.requireUint(2u) != 0u

      preferenceStore.edit {
         it[preference] = value
      }

      return ReceiveResult.Ack
   }

   // Magic numbers are a whole point of this function (protocol constants).
   // Use is not required for memory-only Buffer
   @Suppress("MagicNumber", "MissingUseCall")
   private suspend fun pushVibration() {
      val vibrationPattern = notificationRepository.pollNextVibration()
      logcat { "Next vibration after packets change: ${vibrationPattern?.contentToString() ?: "null"}" }
      if (vibrationPattern == null) {
         return
      }

      val buffer = Buffer()
      for (entry in vibrationPattern) {
         buffer.writeUShort(entry.toUShort())
      }

      val packet = mapOf(
         0u to PebbleDictionaryItem.UInt8(7u),
         1u to PebbleDictionaryItem.Bytes(buffer.readByteArray())
      )
      packetQueue.sendPacket(packet, priority = PRIORITY_VIBRATION)
   }

   private fun requestReinitNow() {
      if (reInitRequestJob?.isActive == true) {
         return
      }
      reInitRequestJob = coroutineScope.launch {
         logcat { "Watch asked for data before saying hello. Requesting a hello." }
         packetQueue.sendPacket(mapOf(0u to PebbleDictionaryItem.UInt8(12u)), priority = PRIORITY_USER_INTERACTION)
      }
   }

   private fun sendReinitRequestAfterAWhile() {
      // If the phone only got briefly disconnected, it will lose all state on the phone, while the watch still thinks
      // it's connected. Send a re-init request packet to get the watch to re-establish the sync

      reInitRequestJob = coroutineScope.launch {
         delay(RE_INIT_REQUEST_WAIT)

         logcat { "We did not receive init packet. Request one from the watch." }

         val packet = mapOf(
            0u to PebbleDictionaryItem.UInt8(12u),
         )
         packetQueue.sendPacket(packet)
      }
   }

   @Inject
   @ContributesBinding(AppScope::class)
   class Factory(
      private val subgraphFactory: WatchappConnectionGraph.Factory,
   ) : WatchAppConnection.Factory {
      override fun create(watch: WatchIdentifier, scope: CoroutineScope): WatchAppConnection {
         return subgraphFactory.create(scope, watch).createWatchappConnection()
      }
   }
}

internal const val PRIORITY_USER_INTERACTION = 2
// Below the buzz: speculative preloads must never hold back the buzz of a new notification.
internal const val PRIORITY_PRELOAD_WATCH_TEXT = -2
internal const val PRIORITY_WATCH_TEXT = 1
internal const val PACKET_RESET_WATCH_MIRROR: UByte = 15u
private const val INITIAL_DETAIL_PRELOAD_COUNT = 5

// This should be sent last, so user has everything visible before watch vibrates
internal const val PRIORITY_VIBRATION = -1

private val RE_INIT_REQUEST_WAIT = 2.seconds

private fun PebbleDictionary.fingerprint(): String = entries.sortedBy { it.key }.joinToString { (key, value) ->
   "$key=" + if (value is PebbleDictionaryItem.Bytes) value.value.contentToString() else value.toString()
}

private fun <K, V> mapOfNotNull(vararg pairs: Pair<K, V>?): Map<K, V> =
   pairs.filterNotNull().toMap()
