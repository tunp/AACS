// Distributed under GPLv3 only as specified in repository's root LICENSE file

#pragma once

#include "ChannelHandler.h"
#include "GpsFeed.h"
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <set>
#include <vector>

// Handles the Android Auto sensor channel. Opens the channel, subscribes to
// the LOCATION sensor so the headunit starts streaming GPS, forwards sensor
// messages in both directions (proxy mode) and pushes each received position
// into GpsFeed for gpsd/GeoClue2.
class SensorChannelHandler : public ChannelHandler {
  std::mutex m;
  std::condition_variable cv;
  std::set<int> registered_clients;
  GpsFeed &gpsFeed;

  void sendSensorRequest(int sensorType, long long refreshIntervalMs);

public:
  SensorChannelHandler(uint8_t channelId, GpsFeed &gpsFeed);
  virtual void disconnected(int clientId) override;
  virtual bool handleMessageFromHeadunit(const Message &message) override;
  virtual bool handleMessageFromClient(int clientId, uint8_t channelId,
                                       bool specific,
                                       const std::vector<uint8_t> &data)
      override;
  // Opens the channel and subscribes to LOCATION (runs on its own thread so
  // the blocking channel open never stalls the message pump).
  void start();
  virtual ~SensorChannelHandler();
};