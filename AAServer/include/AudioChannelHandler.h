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
  // The headunit drives A/V sync from the audio clock, and it opens the audio
  // channel even when the host sink is idle. PipeWire then hands us no buffers
  // at all (the tap is idle, not dead), which used to leave the headunit with
  // no audio clock and made it hold video seconds to minutes behind (video-only
  // was instant). So audio is emitted on a fixed 20 ms cadence by pacerLoop:
  // real frames when the tap delivers them, synthesised silence otherwise. The
  // clock then always advances in real time regardless of host activity.
  static constexpr int chunkMs = 20;
  std::thread pacerThread;
  std::atomic<bool> pacerStop{true};
  std::vector<uint8_t> silenceChunk;

  void sendSetupRequest();
  void sendStartIndication();
  bool expectSetupResponse();
  void openChannel();
  void createPipeline();
  void restartPipeline();
  void emitAudio(const uint8_t *data, size_t size);

  static GstFlowReturn new_sample(GstElement *sink, AudioChannelHandler *_this);
  static void pacerLoop(AudioChannelHandler *_this);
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
