#include <audioapi/core/inputs/RecorderConsumers.h>

#include <audioapi/core/AudioConsumer.h>
#include <audioapi/core/utils/AudioFileWriter.h>
#include <audioapi/events/AudioEventPayload.h>
#include <audioapi/events/EventCaller.hpp>
#include <audioapi/utils/AudioFileProperties.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace audioapi {

namespace {

/// How often a valid anchor is refreshed: often enough to follow the device clock's drift.
constexpr int64_t ANCHOR_REFRESH_INTERVAL_NS =
    std::chrono::nanoseconds(std::chrono::seconds(1)).count();
/// How often a missing anchor is asked for again: a stream reports none until it has run a while.
constexpr int64_t ANCHOR_RETRY_INTERVAL_NS =
    std::chrono::nanoseconds(std::chrono::milliseconds(20)).count();

} // namespace

RecorderConsumers::RecorderConsumers(
    std::shared_ptr<EventCaller<AudioEvent::RECORDER_ERROR>> errorEvent,
    const std::shared_ptr<const PlatformFileBackend> &fileBackend,
    Clock nowNs)
    : errorEvent_(std::move(errorEvent)), fileBackend_(fileBackend), nowNs_(std::move(nowNs)) {}

void RecorderConsumers::write(
    const float *const *channels,
    int numFrames,
    const CaptureStamp &stamp) {
  worker_.push(channels, static_cast<size_t>(numFrames), stamp);
}

void RecorderConsumers::setAnchorSource(AnchorSource source) {
  anchorSource_ = std::move(source);
}

Result<NoneType, std::string> RecorderConsumers::prepare(const StreamFormat &format) {
  {
    std::scoped_lock lock(consumersMutex_);

    if (fileProperties_ != nullptr) {
      auto writer = std::make_shared<AudioFileWriter>(errorEvent_, fileProperties_, fileBackend_);
      auto fileResult = writer->prepare(format);
      if (fileResult.is_err()) {
        return Err("Failed to open file for writing: " + fileResult.unwrap_err());
      }
      consumers_.insert(consumers_.begin(), {.consumer = writer, .isPrepared = true});
      file_ = std::move(writer);
    }

    for (auto &listed : consumers_) {
      // The writer, prepared above.
      if (listed.isPrepared) {
        continue;
      }
      auto consumerResult = listed.consumer->prepare(format);
      if (consumerResult.is_err()) {
        return consumerResult;
      }
      listed.isPrepared = true;
    }
  }

  return startWorker(format);
}

Result<NoneType, std::string> RecorderConsumers::reprepare(const StreamFormat &format) {
  worker_.stop();

  std::string failures;
  const auto noteFailure = [&failures](const Result<NoneType, std::string> &result) {
    if (result.is_err()) {
      failures += (failures.empty() ? "" : "; ") + result.unwrap_err();
    }
  };

  {
    std::scoped_lock lock(consumersMutex_);

    for (auto &listed : consumers_) {
      if (!listed.isPrepared) {
        continue;
      }
      auto consumerResult = listed.consumer->reprepare(format);
      listed.isPrepared = consumerResult.is_ok();
      if (listed.consumer == file_) {
        consumerResult = std::move(consumerResult).map_err([](const std::string &error) {
          return "Failed to continue the recording in the new input format: " + error;
        });
      }
      noteFailure(consumerResult);
    }
  }

  noteFailure(startWorker(format));

  if (failures.empty()) {
    return Ok(None);
  }
  return Err(failures);
}

std::shared_ptr<AudioFileWriter> RecorderConsumers::detach() {
  worker_.stop();

  std::scoped_lock lock(consumersMutex_);
  unlist(file_);
  auto file = std::exchange(file_, nullptr);
  for (auto &listed : consumers_) {
    if (listed.isPrepared) {
      reportFailure(listed.consumer->close());
      listed.isPrepared = false;
    }
  }
  return file;
}

Result<FileInfo, std::string> RecorderConsumers::finalize(
    const std::shared_ptr<AudioFileWriter> &detached) {
  if (detached == nullptr) {
    return Ok(FileInfo{});
  }

  return detached->close()
      .map_err([](const std::string &error) { return "Failed to close file: " + error; })
      .map([&detached](NoneType) {
        // A successful close() always leaves an output, and nothing else holds this writer to
        // take it.
        const auto session = *detached->takeOutput();
        std::vector<std::string> fileUris;
        fileUris.reserve(session.filePaths.size());
        for (const auto &filePath : session.filePaths) {
          fileUris.push_back("file://" + filePath);
        }
        return FileInfo{
            .paths = std::move(fileUris),
            .size = session.sizeMB,
            .duration = session.durationSec,
        };
      });
}

Result<NoneType, std::string> RecorderConsumers::enableFile(
    std::shared_ptr<AudioFileProperties> properties) {
  if (properties == nullptr) {
    return Err("File output requires file properties");
  }
  return properties->validate()
      .and_then([this, &properties](NoneType) {
        return fileBackend_->resolveOutputSpec(properties->encoding.format)
            .map([](const EncoderOutputSpec &) { return None; });
      })
      .map([this, &properties](NoneType) {
        std::scoped_lock lock(consumersMutex_);
        fileProperties_ = std::move(properties);
        return None;
      });
}

std::shared_ptr<AudioFileWriter> RecorderConsumers::disableFile() {
  std::scoped_lock lock(consumersMutex_);
  fileProperties_ = nullptr;
  unlist(file_);
  return std::exchange(file_, nullptr);
}

Result<NoneType, std::string> RecorderConsumers::add(
    const std::shared_ptr<AudioConsumer> &consumer,
    const std::optional<StreamFormat> &currentFormat) {
  if (consumer == nullptr) {
    return Err("Recorder consumer is unavailable.");
  }

  std::scoped_lock lock(consumersMutex_);
  const bool isListed = std::ranges::any_of(consumers_, [&consumer](const ListedConsumer &listed) {
    return listed.consumer == consumer;
  });
  if (isListed) {
    return Err("Recorder consumer is already added.");
  }

  ListedConsumer listed{.consumer = consumer};
  if (currentFormat.has_value()) {
    auto prepareResult = consumer->prepare(*currentFormat);
    if (prepareResult.is_err()) {
      return prepareResult;
    }
    listed.isPrepared = true;
  }

  consumers_.push_back(std::move(listed));
  return Ok(None);
}

void RecorderConsumers::remove(const std::shared_ptr<AudioConsumer> &consumer) {
  std::optional<ListedConsumer> unlisted;
  {
    std::scoped_lock lock(consumersMutex_);
    unlisted = unlist(consumer);
  }

  // Unlisted, so the worker no longer reaches it.
  if (unlisted.has_value() && unlisted->isPrepared) {
    reportFailure(consumer->close());
  }
}

std::optional<RecorderConsumers::ListedConsumer> RecorderConsumers::unlist(
    const std::shared_ptr<AudioConsumer> &consumer) {
  auto listed = std::ranges::find(consumers_, consumer, &ListedConsumer::consumer);
  if (listed == consumers_.end()) {
    return std::nullopt;
  }
  auto entry = std::move(*listed);
  consumers_.erase(listed);
  return entry;
}

Result<NoneType, std::string> RecorderConsumers::startWorker(const StreamFormat &format) {
  if (!worker_.start(format)) {
    return Err("Failed to preallocate recorder consumer buffers");
  }
  return Ok(None);
}

void RecorderConsumers::deliver(PendingFrames pending) {
  if (pending.buffer == nullptr) {
    return;
  }

  // Before taking consumersMutex_: the anchor source may take the input's stream lock.
  const CaptureTime time = resolveOnWorker(pending.stamp);

  std::scoped_lock lock(consumersMutex_);
  for (const auto &listed : consumers_) {
    if (listed.isPrepared) {
      reportFailure(listed.consumer->consumeCaptured(*pending.buffer, pending.numFrames, time));
    }
  }
}

CaptureTime RecorderConsumers::resolveOnWorker(const CaptureStamp &stamp) {
  if (stamp.framePosition < 0 || anchorSource_ == nullptr) {
    return stamp.time;
  }

  const int64_t now = nowNs_();
  const bool isNewEpoch = anchorQueriedEpoch_ != stamp.epoch;
  const bool mapsEpoch = anchor_.has_value() && anchor_->epoch == stamp.epoch;
  const int64_t interval = mapsEpoch ? ANCHOR_REFRESH_INTERVAL_NS : ANCHOR_RETRY_INTERVAL_NS;
  if (isNewEpoch || now - anchorQueriedAtNs_ >= interval) {
    anchor_ = anchorSource_();
    anchorQueriedEpoch_ = stamp.epoch;
    anchorQueriedAtNs_ = now;
  }
  return resolve(stamp, anchor_);
}

void RecorderConsumers::reportFailure(const Result<NoneType, std::string> &result) const {
  if (result.is_err() && errorEvent_ != nullptr) {
    errorEvent_->dispatch(StringPayload{.name = "message", .reason = result.unwrap_err()});
  }
}

} // namespace audioapi
