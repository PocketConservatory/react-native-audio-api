#pragma once

#include <fbjni/fbjni.h>
#include <oboe/Oboe.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace audioapi {

using namespace facebook;

class AndroidAudioPlayer;

/// @brief The output device media players open on, set from the Kotlin BluetoothScoLink.
///
/// Invariant: from the platform reporting SCO audio up on a link this process requested until
/// it reports SCO audio down, every media output stream the process opens plays on that link's
/// output. Bringing SCO up makes Android suspend A2DP, and a stream left on the platform's
/// choice keeps playing into the suspended link, silently. Once SCO audio is down they reopen on
/// that headset's A2DP output, because the platform's own routing can keep sending media to the
/// SCO output after a stream was routed there explicitly; that restore holds until the next
/// output device change, even over an output the user picks in the system switcher, and then
/// the platform chooses again. The pin follows the platform's reported SCO audio state, not the
/// requests, since a stream reopened between a request and the platform completing it lands on
/// a device that is about to go silent. Voice-communication players are not pinned: they already follow
/// the communication device.
class NativeOutputRouting : public jni::JavaClass<NativeOutputRouting> {
 public:
  static auto constexpr kJavaDescriptor = "Lcom/swmansion/audioapi/system/NativeOutputRouting;";

  /// Leaves the output device to the platform, which is Oboe's default.
  static constexpr int32_t kSystemDefaultDeviceId = oboe::kUnspecified;

  static void registerNatives();

  /// @brief The device media streams open on; kSystemDefaultDeviceId lets the platform pick.
  static int32_t pinnedOutputDevice();

  /// @brief Lists a player for followPinnedOutputDevice; it drops off once destroyed.
  static void registerPlayer(const std::shared_ptr<AndroidAudioPlayer> &player);

 private:
  static std::atomic<int32_t> pinnedOutputDevice_;
  static std::mutex playersMutex_;
  /// Guarded by playersMutex_, which is never held while a player's own locks are taken.
  static std::vector<std::weak_ptr<AndroidAudioPlayer>> players_;

  static void storePinnedOutputDevice(jni::alias_ref<jni::JClass>, jint deviceId);

  /// @brief Reopens each live player whose stream is not on the current pin. Blocking.
  static void followPinnedOutputDevice(jni::alias_ref<jni::JClass>);

  static void pruneExpiredPlayersLocked();
};

} // namespace audioapi
