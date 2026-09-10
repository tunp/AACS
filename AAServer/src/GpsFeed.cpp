// Distributed under GPLv3 only as specified in repository's root LICENSE file

#include "GpsFeed.h"

#include <fmt/core.h>
#include <fmt/format.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <cmath>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>

GpsFeed::~GpsFeed() {
  if (masterFd >= 0)
    close(masterFd);
  if (!linkPath.empty())
    unlink(linkPath.c_str());
}

bool GpsFeed::open(const std::string &link) {
  if (link.empty())
    return false;
  masterFd = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  if (masterFd < 0) {
    std::cout << "GpsFeed: posix_openpt failed: " << strerror(errno) << std::endl;
    return false;
  }
  if (grantpt(masterFd) != 0 || unlockpt(masterFd) != 0) {
    std::cout << "GpsFeed: grantpt/unlockpt failed: " << strerror(errno)
              << std::endl;
    close(masterFd);
    masterFd = -1;
    return false;
  }
  char *name = ptsname(masterFd);
  if (!name) {
    std::cout << "GpsFeed: ptsname failed: " << strerror(errno) << std::endl;
    close(masterFd);
    masterFd = -1;
    return false;
  }
  ptyPath = name;
  unlink(link.c_str());
  if (symlink(ptyPath.c_str(), link.c_str()) != 0) {
    std::cout << "GpsFeed: symlink " << link << " -> " << ptyPath
              << " failed: " << strerror(errno) << std::endl;
    close(masterFd);
    masterFd = -1;
    return false;
  }
  linkPath = link;
  enabled_ = true;
  std::cout << "GpsFeed: feeding car GPS to gpsd via " << link << " (pty "
            << ptyPath << ")" << std::endl;
  return true;
}

std::string GpsFeed::checksum(const std::string &body) {
  unsigned char cs = 0;
  for (char c : body)
    cs ^= (unsigned char)c;
  return fmt::format("{:02X}", cs);
}

void GpsFeed::writeNmea(const std::string &sentence) {
  if (masterFd < 0)
    return;
  std::string msg = "$" + sentence + "*" + checksum(sentence) + "\r\n";
  ::write(masterFd, msg.data(), msg.size());
}

namespace {
// Formats a decimal degree value as NMEA ddmm.mmmm / dddmm.mmmm.
std::string nmeaCoordinate(double deg, bool longitude) {
  double absolute = std::fabs(deg);
  int degWhole = (int)absolute;
  double minutes = (absolute - degWhole) * 60.0;
  if (longitude)
    return fmt::format("{:03d}{:07.4f}", degWhole, minutes);
  return fmt::format("{:02d}{:07.4f}", degWhole, minutes);
}
} // namespace

void GpsFeed::onLocationFix(double latDeg, double lonDeg, double accuracy,
                            double altitude, double speedMps,
                            double bearingDeg) {
  if (!enabled_)
    return;

  time_t now = time(nullptr);
  struct tm utc;
  gmtime_r(&now, &utc);
  std::string timeStr = fmt::format("{:02d}{:02d}{:02d}.00", utc.tm_hour,
                                    utc.tm_min, utc.tm_sec);
  std::string dateStr =
      fmt::format("{:02d}{:02d}{:02d}", utc.tm_mday, utc.tm_mon + 1,
                  utc.tm_year % 100);

  char latHemis = latDeg >= 0 ? 'N' : 'S';
  char lonHemis = lonDeg >= 0 ? 'E' : 'W';
  std::string latStr = nmeaCoordinate(latDeg, false);
  std::string lonStr = nmeaCoordinate(lonDeg, true);

  std::string speedField;
  if (speedMps > 0)
    speedField = fmt::format("{:.1f}", speedMps * 1.94384449); // m/s -> knots
  std::string courseField;
  if (bearingDeg >= 0 && bearingDeg <= 360)
    courseField = fmt::format("{:.1f}", bearingDeg);
  std::string altField;
  if (altitude != 0)
    altField = fmt::format("{:.1f}", altitude);

  writeNmea(fmt::format("GPRMC,{0},A,{1},{2},{3},{4},{5},{6},{7},,,A", timeStr,
                        latStr, latHemis, lonStr, lonHemis, speedField,
                        courseField, dateStr));
  writeNmea(fmt::format("GPGGA,{0},{1},{2},{3},{4},1,0,0.0,{5},M,0.0,M,,",
                        timeStr, latStr, latHemis, lonStr, lonHemis,
                        altField));
}