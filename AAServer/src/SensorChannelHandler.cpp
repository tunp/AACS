// Distributed under GPLv3 only as specified in repository's root LICENSE file

#include "SensorChannelHandler.h"
#include "GPSLocation.pb.h"
#include "SensorEventIndication.pb.h"
#include "SensorRequest.pb.h"
#include "SensorStartResponse.pb.h"
#include "enums.h"
#include "utils.h"
#include <iostream>
#include <linux/types.h>
#include <thread>

using namespace std;

SensorChannelHandler::SensorChannelHandler(uint8_t channelId, GpsFeed &gpsFeed)
    : ChannelHandler(channelId), gpsFeed(gpsFeed) {
  cout << "SensorChannelHandler: " << (int)channelId << endl;
}

SensorChannelHandler::~SensorChannelHandler() {}

void SensorChannelHandler::sendSensorRequest(int sensorType,
                                             long long refreshIntervalMs) {
  std::vector<uint8_t> plainMsg;
  pushBackInt16(plainMsg, SensorChannelMessageType::SensorRequest);
  tag::aas::SensorRequest sensorRequest;
  sensorRequest.set_sensor_type((tag::aas::SensorType_Enum)sensorType);
  sensorRequest.set_refresh_interval_ms(refreshIntervalMs);
  int bufSize = sensorRequest.ByteSize();
  uint8_t buffer[bufSize];
  if (!sensorRequest.SerializeToArray(buffer, bufSize))
    throw aa_runtime_error("sensorRequest.SerializeToArray failed");
  copy(buffer, buffer + bufSize, back_inserter(plainMsg));
  cout << "SensorChannelHandler: subscribing to sensor type " << sensorType
       << " every " << refreshIntervalMs << " ms" << endl;
  sendToHeadunit(channelId, FrameType::Bulk | EncryptionType::Encrypted,
                 plainMsg);
}

void SensorChannelHandler::start() {
  if (!gpsFeed.enabled())
    return;
  thread([this]() {
    try {
      ChannelHandler::openChannel();
      sendSensorRequest(1 /* SensorType::Location */, 1000);
    } catch (const std::exception &ex) {
      cout << "SensorChannelHandler: " << ex.what() << endl;
    }
  }).detach();
}

bool SensorChannelHandler::handleMessageFromHeadunit(const Message &message) {
  if (ChannelHandler::handleMessageFromHeadunit(message))
    return true;
  bool messageHandled = false;
  {
    unique_lock<mutex> lk(m);
    auto msg = message.content;
    const __u16 *shortView = (const __u16 *)(msg.data());
    auto messageType = be16_to_cpu(shortView[0]);
    if (messageType == SensorChannelMessageType::SensorStartResponse) {
      tag::aas::SensorStartResponse response;
      response.ParseFromArray(msg.data() + 2, msg.size() - 2);
      cout << "SensorChannelHandler: start response status="
           << response.status() << endl;
      messageHandled = true;
    } else if (messageType == SensorChannelMessageType::SensorEventIndication) {
      tag::aas::SensorEventIndication indication;
      if (indication.ParseFromArray(msg.data() + 2, msg.size() - 2)) {
        if (indication.gps_location_size() > 0) {
          const auto &loc = indication.gps_location(0);
          if (loc.has_latitude() && loc.has_longitude()) {
            if (gpsFeed.enabled())
              gpsFeed.onLocationFix(
                  loc.latitude() / 10000000.0, loc.longitude() / 10000000.0,
                  loc.has_accuracy() ? loc.accuracy() : 0.0,
                  loc.has_altitude() ? loc.altitude() / 1000.0 : 0.0,
                  loc.has_speed() ? loc.speed() / 1000.0 : 0.0,
                  loc.has_bearing() ? loc.bearing() / 10.0 : -1.0);
          }
        }
      }
      for (auto &&rc : registered_clients)
        sendToClient(rc, channelId, 0x00, message.content);
      messageHandled = true;
    } else if (messageType == SensorChannelMessageType::SensorError) {
      for (auto &&rc : registered_clients)
        sendToClient(rc, channelId, 0x00, message.content);
      messageHandled = true;
    }
  }
  cv.notify_all();
  return messageHandled;
}

bool SensorChannelHandler::handleMessageFromClient(
    int clientId, uint8_t channelId, bool specific,
    const vector<uint8_t> &data) {
  registered_clients.insert(clientId);
  ChannelHandler::openChannel();
  uint8_t flags = EncryptionType::Encrypted | FrameType::Bulk;
  if (specific)
    flags |= MessageTypeFlags::Specific;
  sendToHeadunit(this->channelId, flags, data);
  return true;
}

void SensorChannelHandler::disconnected(int clientId) {
  registered_clients.erase(clientId);
}