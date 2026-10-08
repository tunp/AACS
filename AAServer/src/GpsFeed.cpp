// Distributed under GPLv3 only as specified in repository's root LICENSE file

#include "GpsFeed.h"

#include <fmt/core.h>
#include <fmt/format.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <algorithm>
#include <cmath>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <errno.h>

GpsFeed::~GpsFeed() {
  if (masterFd >= 0)
    close(masterFd);
  if (!linkPath.empty())
    unlink(linkPath.c_str());
  for (int fd : clients)
    close(fd);
  if (serverFd >= 0)
    close(serverFd);
  if (!socketPath.empty())
    unlink(socketPath.c_str());
}

bool GpsFeed::open(const std::string &link) {
  if (link.empty())
    return false;
  masterFd = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  if (masterFd < 0) {
    std::cout << "GpsFeed: posix_openpt failed: " << strerror(errno)
              << std::endl;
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
  chmod(ptyPath.c_str(), 0666);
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

bool GpsFeed::openSocket(const std::string &path) {
  if (path.empty())
    return false;
  unlink(path.c_str());
  serverFd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (serverFd < 0) {
    std::cout << "GpsFeed: socket() failed: " << strerror(errno) << std::endl;
    return false;
  }
  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
  if (bind(serverFd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    std::cout << "GpsFeed: bind(" << path << ") failed: " << strerror(errno)
              << std::endl;
    close(serverFd);
    serverFd = -1;
    return false;
  }
  if (listen(serverFd, 1) < 0) {
    std::cout << "GpsFeed: listen() failed: " << strerror(errno) << std::endl;
    close(serverFd);
    serverFd = -1;
    unlink(path.c_str());
    return false;
  }
  chmod(path.c_str(), 0666);
  socketPath = path;
  enabled_ = true;
  std::cout << "GpsFeed: feeding car GPS to GeoClue2 via " << path
            << std::endl;
  return true;
}

bool GpsFeed::openCsvLog(const std::string &path) {
  if (path.empty())
    return false;
  csvLog.open(path, std::ios::out | std::ios::app);
  if (!csvLog.is_open()) {
    std::cout << "GpsFeed: cannot open CSV log " << path << ": "
              << strerror(errno) << std::endl;
    return false;
  }
  csvLog.seekp(0, std::ios::end);
  if (csvLog.tellp() == 0)
    csvLog << "utc,latitude,longitude,accuracy_m,altitude_m,speed_mps,"
              "bearing_deg\n";
  csvLog.flush();
  enabled_ = true;
  std::cout << "GpsFeed: logging car GPS fixes to " << path << std::endl;
  return true;
}

std::string GpsFeed::checksum(const std::string &body) {
  unsigned char cs = 0;
  for (char c : body)
    cs ^= (unsigned char)c;
  return fmt::format("{:02X}", cs);
}

void GpsFeed::acceptClients() {
  if (serverFd < 0)
    return;
  for (;;) {
    int fd = accept4(serverFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
      break;
    std::cout << "GpsFeed: GeoClue2 connected" << std::endl;
    clients.push_back(fd);
  }
}

void GpsFeed::writeNmea(const std::string &sentence) {
  std::string msg = "$" + sentence + "*" + checksum(sentence) + "\r\n";

  if (masterFd >= 0)
    ::write(masterFd, msg.data(), msg.size());

  if (serverFd >= 0)
    acceptClients();

  auto it = clients.begin();
  while (it != clients.end()) {
    ssize_t n = ::write(*it, msg.data(), msg.size());
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
      std::cout << "GpsFeed: GeoClue2 disconnected" << std::endl;
      close(*it);
      it = clients.erase(it);
    } else {
      ++it;
    }
  }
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

constexpr double kEarthRadiusMeters = 6371000.8;

// Great-circle distance between two fixes in meters (haversine).
double distanceMeters(double lat1, double lon1, double lat2, double lon2) {
  double sinLat = std::sin((lat2 - lat1) * M_PI / 180.0 / 2.0);
  double sinLon = std::sin((lon2 - lon1) * M_PI / 180.0 / 2.0);
  double a = sinLat * sinLat +
             std::cos(lat1 * M_PI / 180.0) * std::cos(lat2 * M_PI / 180.0) *
                 sinLon * sinLon;
  return kEarthRadiusMeters * 2.0 * std::atan2(std::sqrt(a), std::sqrt(1.0 - a));
}

// Initial bearing from fix 1 to fix 2 in degrees, in the range [0, 360).
double bearingDegrees(double lat1, double lon1, double lat2, double lon2) {
  double phi1 = lat1 * M_PI / 180.0;
  double phi2 = lat2 * M_PI / 180.0;
  double dLon = (lon2 - lon1) * M_PI / 180.0;
  double y = std::sin(dLon) * std::cos(phi2);
  double x = std::cos(phi1) * std::sin(phi2) -
             std::sin(phi1) * std::cos(phi2) * std::cos(dLon);
  return std::fmod(std::atan2(y, x) * 180.0 / M_PI + 360.0, 360.0);
}
} // namespace

void GpsFeed::onLocationFix(double latDeg, double lonDeg, double accuracy,
                            double altitude, double speedMps,
                            double bearingDeg) {
  if (!enabled_)
    return;

  time_t now = time(nullptr);
  double speed = speedMps;
  double bearing = bearingDeg;

  if (hasPrevFix_ && now != prevTime_) {
    double dt = difftime(now, prevTime_);
    double dist = distanceMeters(prevLat_, prevLon_, latDeg, lonDeg);
    if (dt > 0 && dist > 0) {
      double computedSpeed = dist / dt;
      if (speed <= 0)
        speed = computedSpeed;
      if ((bearing < 0 || bearing > 360) && dist > 5.0)
        bearing = bearingDegrees(prevLat_, prevLon_, latDeg, lonDeg);
    }
  }
  prevLat_ = latDeg;
  prevLon_ = lonDeg;
  prevTime_ = now;
  hasPrevFix_ = true;

  if (csvLog.is_open()) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm utcMs;
    gmtime_r(&ts.tv_sec, &utcMs);
    csvLog << fmt::format("{:04d}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}.{:03d}Z,"
                          "{:.7f},{:.7f},{:.1f},{:.1f},{:.3f},{:.1f}\n",
                          utcMs.tm_year + 1900, utcMs.tm_mon + 1,
                          utcMs.tm_mday, utcMs.tm_hour, utcMs.tm_min,
                          utcMs.tm_sec, ts.tv_nsec / 1000000, latDeg, lonDeg,
                          accuracy, altitude, speed, bearing);
    csvLog.flush();
  }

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
  if (speed > 0)
    speedField = fmt::format("{:.1f}", speed * 1.94384449); // m/s -> knots
  std::string courseField;
  if (bearing >= 0 && bearing <= 360)
    courseField = fmt::format("{:.1f}", bearing);
  std::string altField;
  if (altitude != 0)
    altField = fmt::format("{:.1f}", altitude);

  writeNmea(fmt::format("GPRMC,{0},A,{1},{2},{3},{4},{5},{6},{7},,,A", timeStr,
                        latStr, latHemis, lonStr, lonHemis, speedField,
                        courseField, dateStr));
  // GeoClue has no accuracy field in NMEA; it derives one from the GGA HDOP
  // with a coarse lookup (get_accuracy_from_hdop, src/gclue-location.c):
  //   <= 1 -> 0 m   <= 2 -> 1 m   <= 5 -> 3 m   <= 10 -> 50 m   <= 20 -> 100 m
  // HDOP 0.0 therefore reports 0 m, which clients such as Organic Maps and
  // Geocode treat as invalid. 1.5 falls in the (1, 2] bucket, so GeoClue
  // reports 1 m. Only GGA can set the accuracy (a lone RMC falls back to 5 m),
  // so both sentences above must be emitted.
  constexpr double kHdop = 1.5;
  writeNmea(fmt::format("GPGGA,{0},{1},{2},{3},{4},1,0,{5:0.1f},{6},M,0.0,M,,",
                        timeStr, latStr, latHemis, lonStr, lonHemis, kHdop,
                        altField));
}
