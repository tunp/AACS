// Distributed under GPLv3 only as specified in repository's root LICENSE file

#pragma once

#include "ChannelHandler.h"
#include <atomic>
#include <gst/gst.h>
#include <thread>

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

  void createPipeline();
  void restartPipeline();
  static GstFlowReturn new_sample(GstElement *sink, VideoChannelHandler *_this);
  static void watchdogLoop(VideoChannelHandler *_this);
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
