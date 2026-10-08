// Distributed under GPLv3 only as specified in repository's root LICENSE file

#pragma once

#include "ChannelHandler.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <gst/gst.h>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Streams the audio the desktop plays to the headunit's Android Auto media
// audio channel, so whatever runs on this machine is audible in the car. The
// source is the monitor of the local PipeWire sink (the same kind of tap
// screencast2snowmix does for video), re-chunked to the S16LE format the
// headunit advertised for the channel.
class AudioChannelHandler : public ChannelHandler {
public:
  // The AudioConfig the headunit advertised for its audio media channel.
  struct AudioFormat {
    uint32_t sampleRate = 48000;
    uint32_t bitsPerSample = 16;
    uint32_t channelCount = 2;
  };

private:
  AudioFormat format;
  // Empty or "monitor": monitor ports of the default sink. Anything else is
  // passed to pipewiresrc as target-object (a PipeWire node id or node.name).
  std::string source;

  std::mutex m;
  std::condition_variable cv;
  bool gotSetupResponse = false;
  // Set once the channel handshake completed; buffers are consumed but not
  // forwarded while this is false.
  std::atomic<bool> streaming{false};

  GstElement *pipeline = nullptr;
  std::atomic<bool> watchdogStop{true};
  std::thread watchdogThread;
  // Monotonic milliseconds of the last buffer the tap delivered. A monitor
  // that stops feeding can still report PLAYING, so the buffer flow - not the
  // pipeline state - is what tells us the node is alive.
  std::atomic<int64_t> lastBufferMs{0};
  std::atomic<bool> nodeDelivered{false};
  std::atomic<int> stallStreak{0};
  static constexpr int64_t stallTimeoutMs = 3000;
  static constexpr int64_t maxStallTimeoutMs = 30000;
  std::atomic<bool> setupStop{true};
  std::thread setupThread;
  // A failed handshake is retried, but not in a tight loop.
  static constexpr int setupRetryMs = 2000;

  // PipeWire hands out quantum sized (and therefore uneven) buffers while the
  // headunit's jitter buffer is happiest with a regular cadence, so buffers
  // are re-chunked to 20 ms of audio. Guarded separately from m so the
  // watchdog can drop the partial chunk while never blocking the headunit
  // message handling behind a send.
  std::mutex pendingMutex;
  std::size_t chunkBytes = 0;
  std::vector<uint8_t> pending;
  int64_t lastPts = 0;
  // While the local sink only carries silence there is nothing worth sending
  // (the default sink here is often a dummy output), so silent chunks are
  // dropped - but one packet still goes out every keepaliveMs so the headunit
  // does not treat the channel as stalled.
  std::chrono::steady_clock::time_point lastKeepalive;
  static constexpr int keepaliveMs = 500;
  uint64_t sentPackets = 0;
  uint64_t mutedPackets = 0;
  uint64_t logAtPackets = 250;

  void sendSetupRequest();
  void sendStartIndication();
  bool expectSetupResponse();
  void openChannel();
  void createPipeline();
  void restartPipeline();
  void emitAudio(const uint8_t *data, size_t size);

  static GstFlowReturn new_sample(GstElement *sink, AudioChannelHandler *_this);
  static void watchdogLoop(AudioChannelHandler *_this);
  static void setupLoop(AudioChannelHandler *_this);
  static void error_cb(GstBus *bus, GstMessage *msg,
                       AudioChannelHandler *_this);

public:
  AudioChannelHandler(uint8_t channelId, const AudioFormat &format,
                      const std::string &source);
  bool handleMessageFromHeadunit(const Message &message) override;
  bool handleMessageFromClient(int clientId, uint8_t channelId, bool specific,
                               const std::vector<uint8_t> &data) override;
  void disconnected(int clientId) override;
  ~AudioChannelHandler() override;
};
