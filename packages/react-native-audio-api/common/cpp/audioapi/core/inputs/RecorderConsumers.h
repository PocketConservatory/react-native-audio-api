#pragma once

#include <audioapi/core/AudioConsumer.h>
#include <audioapi/core/inputs/CaptureTime.h>
#include <audioapi/core/inputs/FileInfo.h>
#include <audioapi/core/utils/AudioFileWriter.h>
#include <audioapi/core/utils/OutputTimestamp.h>
#include <audioapi/encoding/StreamFormat.h>
#include <audioapi/events/AudioEvent.h>
#include <audioapi/utils/AudioBufferOffloader.hpp>
#include <audioapi/utils/Macros.h>
#include <audioapi/utils/Result.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace audioapi {

class AudioFileProperties;
struct PlatformFileBackend;
template <AudioEvent Event>
class EventCaller;

/// @brief What a recorder writes its frames to: one list of AudioConsumers, each prepared for the
/// stream format a session delivers and fed by one effects worker, so the audio thread only copies
/// a buffer into a pool slot and hands it on.
///
/// Added consumers stay across sessions and are closed by detach(). The session's file writer
/// (file_) is created at prepare() and leaves unclosed with detach(), for finalize().
///
/// Control calls are not synchronized with each other: the owner serializes them, and disarms its
/// input before prepare(), reprepare() and detach(), the only calls that start or stop the worker.
/// write() runs on the audio thread alongside the rest and never blocks.
///
/// The worker resolves each buffer's CaptureStamp to the CaptureTime its consumers receive, through
/// an anchor it caches from the anchor source: queried at once for a stamp of a new epoch, then at
/// most once a second while it maps that epoch, and every 20 ms while it does not.
class RecorderConsumers final {
 public:
  using AnchorSource = std::function<std::optional<CaptureAnchor>()>;
  using Clock = std::function<int64_t()>;

  /// Writes files through @p fileBackend. The file writer's errors and every failed consume() of a
  /// listed consumer are reported through @p errorEvent. @p nowNs times anchor refreshes.
  RecorderConsumers(
      std::shared_ptr<EventCaller<AudioEvent::RECORDER_ERROR>> errorEvent,
      const std::shared_ptr<const PlatformFileBackend> &fileBackend,
      Clock nowNs = steadyClockNowNs);
  DELETE_COPY_AND_MOVE(RecorderConsumers);

  /// Audio thread. @p channels holds one pointer per channel of the prepared format, each to
  /// @p numFrames float32 samples, valid only for the call; @p stamp times the first frame. A
  /// buffer that finds no free pool slot reaches no consumer.
  void write(const float *const *channels, int numFrames, const CaptureStamp &stamp);

  /// Where the worker gets the anchors that resolve stamps carrying a stream position. Called on
  /// the worker, so set it while no session is prepared. Without one, such stamps keep their own
  /// time.
  void setAnchorSource(AnchorSource source);

  /// A session starts delivering @p format: prepares a new file writer when the file is enabled
  /// and lists it first, then prepares every listed consumer, then starts the worker. Stops at the first consumer that fails,
  /// leaving the ones before it prepared; detach() closes them again.
  Result<NoneType, std::string> prepare(const StreamFormat &format);

  /// The session now delivers @p format. The worker first hands every queued buffer of the old
  /// format to the consumers; then every prepared consumer is reprepared.
  /// Every one is attempted, so none is left prepared for the old format: one that fails stays
  /// off until the next prepare(). Returns the failures, joined.
  Result<NoneType, std::string> reprepare(const StreamFormat &format);

  /// The session ended: the worker hands on what it holds and stops, the writer leaves the list
  /// unclosed, with this session's file, and the consumers left are closed and stay listed for the
  /// next prepare().
  std::shared_ptr<AudioFileWriter> detach();

  /// Closes what detach() or disableFile() handed over. Run with no recorder mutex held: closing
  /// the writer joins its worker thread. The file URIs are collected only after that join, once a
  /// rotation in flight has reported its file.
  static Result<FileInfo, std::string> finalize(const std::shared_ptr<AudioFileWriter> &detached);

  /// Takes effect at the next prepare(). Fails on properties this platform cannot write.
  Result<NoneType, std::string> enableFile(std::shared_ptr<AudioFileProperties> properties);
  /// Takes effect at once: unlists the writer and hands it over, with the file it has open, for
  /// finalize().
  /// Buffers still queued for the worker are not written to it.
  std::shared_ptr<AudioFileWriter> disableFile();

  /// With @p currentFormat, a session is running and @p consumer is prepared for it at once; one
  /// that cannot be prepared, or is listed already, is not added.
  Result<NoneType, std::string> add(
      const std::shared_ptr<AudioConsumer> &consumer,
      const std::optional<StreamFormat> &currentFormat);
  /// Closes @p consumer if it was prepared. Not listed: nothing happens.
  void remove(const std::shared_ptr<AudioConsumer> &consumer);

 private:
  struct ListedConsumer {
    std::shared_ptr<AudioConsumer> consumer;
    bool isPrepared = false;
  };

  /// Takes @p consumer out of the list and returns its entry; empty when not listed. The caller
  /// holds consumersMutex_.
  std::optional<ListedConsumer> unlist(const std::shared_ptr<AudioConsumer> &consumer);
  Result<NoneType, std::string> startWorker(const StreamFormat &format);
  /// Worker thread.
  void deliver(PendingFrames pending);
  /// Worker thread. Refreshes anchor_ as the class describes, then resolves @p stamp with it.
  CaptureTime resolveOnWorker(const CaptureStamp &stamp);
  /// Reports a consumer's failed consume() or close() as the recorder's error event.
  void reportFailure(const Result<NoneType, std::string> &result) const;

  /// Guards the members below between control calls and the worker; never taken on the audio
  /// thread.
  std::mutex consumersMutex_;
  /// What the next session's file is written with; null while the file is disabled.
  std::shared_ptr<AudioFileProperties> fileProperties_;
  /// The session's writer, the first entry of consumers_; empty without a session or with the file
  /// disabled.
  std::shared_ptr<AudioFileWriter> file_;
  std::vector<ListedConsumer> consumers_;

  std::shared_ptr<EventCaller<AudioEvent::RECORDER_ERROR>> errorEvent_;
  std::shared_ptr<const PlatformFileBackend> fileBackend_;

  AnchorSource anchorSource_;
  Clock nowNs_;
  /// Worker thread only: the cached anchor, and the epoch and moment it was last queried for.
  std::optional<CaptureAnchor> anchor_;
  std::optional<uint32_t> anchorQueriedEpoch_;
  int64_t anchorQueriedAtNs_ = 0;

  /// Runs only while a session is prepared; started and stopped only while the input is disarmed.
  /// Last, so its worker is joined before the consumers it delivers to go.
  AudioBufferOffloader worker_{[this](PendingFrames pending) { deliver(std::move(pending)); }};
};

} // namespace audioapi
