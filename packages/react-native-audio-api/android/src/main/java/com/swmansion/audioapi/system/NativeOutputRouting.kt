package com.swmansion.audioapi.system

import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.ThreadPoolExecutor
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/** The output device the native players open on, see `NativeOutputRouting.h`. */
object NativeOutputRouting {
  init {
    System.loadLibrary("react-native-audio-api")
  }

  /** Oboe's `kUnspecified`: the platform picks the output device. */
  private const val SYSTEM_DEFAULT_DEVICE_ID = 0

  private const val FOLLOW_THREAD_KEEP_ALIVE_S = 15L

  /**
   * Runs the player reopens one at a time. Its one thread exits when idle, so the executor
   * needs no shutdown.
   */
  private val followExecutor = ThreadPoolExecutor(0, 1, FOLLOW_THREAD_KEEP_ALIVE_S, TimeUnit.SECONDS, LinkedBlockingQueue())

  /** Set while a reopen waits in [followExecutor]; it covers any pin made meanwhile. */
  private val followPending = AtomicBoolean(false)

  /**
   * Makes media output play on [deviceId], or on the platform's choice when null, and reopens
   * the live players onto it in the background. Returns at once, so it is safe on the main
   * thread and under the input router's locks.
   */
  @JvmStatic
  fun pinOutputDevice(deviceId: Int?) {
    storePinnedOutputDevice(deviceId ?: SYSTEM_DEFAULT_DEVICE_ID)

    if (followPending.getAndSet(true)) {
      return
    }

    followExecutor.execute {
      // Cleared before reopening, so a pin made from here on queues a reopen of its own.
      followPending.set(false)
      followPinnedOutputDevice()
    }
  }

  /** Stores the pin only; streams opened from now on use it. */
  @JvmStatic
  private external fun storePinnedOutputDevice(deviceId: Int)

  /** Reopens every live media player that is not on the current pin. Blocks while they reopen. */
  @JvmStatic
  private external fun followPinnedOutputDevice()
}
