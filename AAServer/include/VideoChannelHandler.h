// Distributed under GPLv3 only as specified in repository's root LICENSE file

#pragma once

#include "ChannelHandler.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <gst/gst.h>
#include <mutex>
#include <sys/types.h>
#include <thread>
#include <vector>

class VideoChannelHandler : public ChannelHandler {
  bool gotSetupResponse;
  std::mutex m;
  std::condition_variable cv;
  bool channelOpened;
  bool firstSample;

  void sendSetupRequest();
  bool expectSetupResponse();
  void sendStartIndication();
  void sendVideoFocusIndication();

  GstElement *pipeline;
  std::thread watchdogThread;
  std::atomic<bool> watchdogStop;

  // shmsrc never reconnects. screencast2snowmix recreates /tmp/aacs_mixer (and
  // its shared memory) on every restart, so once the socket inode changes the
  // pipeline is attached to a dead shm and only repeats the last frame. Track
  // the socket identity to detect this and rebuild the pipeline (see
  // watchdogLoop).
  bool haveMixerIdentity = false;
  dev_t mixerDev = 0;
  ino_t mixerIno = 0;

  // Duplicate-frame suppression: identical raw frames are dropped before the
  // encoder and the last encoded frame is re-sent at the fixed frame rate, so
  // a static screen no longer burns CPU in x264/videoconvert/videoscale.
  std::mutex streamMutex;
  std::vector<uint8_t> lastEncodedFrame;
  bool haveCachedFrame = false;
  int64_t lastPts = 0;
  std::chrono::steady_clock::time_point lastEncodedAt =
      std::chrono::steady_clock::now();
  // 2026-10-09 experiment: the headunit schedules by the PTS in
  // MediaWithTimestampIndication. Measured lag with host monotonic-µs ~5s,
  // epoch-ms ~9s, monotonic-ms ~11s, and no timestamp (MediaIndication) ~16s.
  // So it genuinely needs a monotonic-microsecond PTS; this is the best
  // configuration. Flag kept so the alternatives can be retried cheaply.
  static constexpr bool videoTimestamp = true;
  uint64_t prevHash = 0;
  bool havePrevHash = false;
  // Even a static picture is pushed through the encoder / re-sent from the
  // cache at least this often so the headunit keeps receiving fresh frames and
  // periodic keyframes. This is the only traffic on a motionless screen, so it
  // is deliberately slow: a fast duplicate rate made the headunit buffer stale
  // copies ahead of real frames (extra latency).
  static constexpr int staticRefreshMs = 2000;
  // 2026-10-09 experiments (all end-to-end on the Kia): ~1 fps static dedup
  // gave the best lag (~5 s); 25 fps of re-sent cached P-frames gave "very
  // long"; 30 fps of real encoded frames gave ~10 s. So latency grows with the
  // delivered frame rate - the headunit's decode/display is the bottleneck and
  // extra frames only queue. Keep dedup ON (low rate). true = drop duplicate
  // raw frames before x264.
  static constexpr bool dedupRawFrames = true;
  std::chrono::steady_clock::time_point lastAllowedAt =
      std::chrono::steady_clock::now();
  std::thread repeaterThread;
  std::atomic<bool> repeaterStop{true};

  // Ack-based pacing. MediaAckIndication (one per media frame the headunit
  // has taken off the wire) is the only signal we get for how fast the
  // headunit can really consume video. Without it the encoder pushed 30 fps /
  // 4 Mbps unconditionally: the headunit fell ~15 s behind and finally stopped
  // reading the bulk endpoint at all (ep1 write() blocked, audio shed, no
  // inbound traffic).
  //
  // At most maxFramesInFlight frames may be un-acked. new_sample blocks until
  // an ack frees a slot, which pushes the backpressure into the GStreamer
  // pipeline: frames are then dropped *before* x264 (leaky queues), so the
  // H.264 reference chain stays intact and every encoded frame is delivered.
  //
  // After ackStallTimeouts consecutive ackWaitMs timeouts the headunit is
  // considered stalled (it has stopped consuming, e.g. after switching to its
  // native UI without us pausing, or because its receive buffer is full).
  // While stalled we must NOT keep pushing at the timeout rate: that refills
  // sendQueue up to its 1 MiB cap, starves the ping/control traffic behind it
  // and ends with the headunit reporting "phone does not react". Instead only
  // one probe frame per stallProbeMs goes out, which is cheap enough to keep
  // control flowing while still detecting ack recovery.
  std::mutex gateMutex;
  std::condition_variable gateCv;
  int framesInFlight = 0;
  int consecutiveTimeouts = 0;
  bool stalled = false;
  std::chrono::steady_clock::time_point lastSendAt =
      std::chrono::steady_clock::now();
  static constexpr int maxFramesInFlight = 2;
  static constexpr int ackWaitMs = 500;
  static constexpr int ackStallTimeouts = 4;
  static constexpr int stallProbeMs = 2000;

  bool acquireSendSlot(int waitMs);
  void onMediaAck();
  void resetSendGate();

  void createPipeline();
  void restartPipeline(bool reconnect = false);
  // Headunit focus: VIDEO_FOCUS_PROJECTED (1/4) means the headunit shows our
  // video, VIDEO_FOCUS_NATIVE (2/3) means it switched to its own UI and we
  // must stop streaming. While unfocused the pipeline stays warm (buffers are
  // dropped at the shmsrc probe) and on regaining focus the encoder is forced
  // to emit an IDR so the decoder can resync immediately.
  std::atomic<bool> videoPaused{false};
  std::atomic<bool> keyPending{false};
  GstElement *x264enc = nullptr;
  void setVideoFocus(bool projected);

  static GstFlowReturn new_sample(GstElement *sink, VideoChannelHandler *_this);
  static void watchdogLoop(VideoChannelHandler *_this);
  static GstPadProbeReturn dupProbe(GstPad *pad, GstPadProbeInfo *info,
                                    gpointer user_data);
  static void repeaterLoop(VideoChannelHandler *_this);
  void openChannel();

public:
  VideoChannelHandler(uint8_t channelId);
  virtual void disconnected(int clientId);
  virtual bool handleMessageFromHeadunit(const Message &message);
  virtual bool handleMessageFromClient(int clientId, uint8_t channelId,
                                       bool specific,
                                       const std::vector<uint8_t> &data);
  virtual ~VideoChannelHandler();
};
