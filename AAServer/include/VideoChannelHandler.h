// Distributed under GPLv3 only as specified in repository's root LICENSE file

#pragma once

#include "ChannelHandler.h"
#include <atomic>
#include <chrono>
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
  uint64_t prevHash = 0;
  bool havePrevHash = false;
  // Even a static picture is pushed through the encoder at least this often
  // so the headunit keeps receiving fresh frames and periodic keyframes; the
  // repeater fills the gaps up to the fixed 30 fps rate.
  std::chrono::steady_clock::time_point lastAllowedAt =
      std::chrono::steady_clock::now();
  std::thread repeaterThread;
  std::atomic<bool> repeaterStop{true};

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
