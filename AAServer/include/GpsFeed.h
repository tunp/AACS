// Distributed under GPLv3 only as specified in repository's root LICENSE file

#pragma once

#include <cstdint>
#include <ctime>
#include <fstream>
#include <string>
#include <vector>

// Exposes the car GPS position received over the Android Auto sensor channel
// as NMEA sentences over a Unix domain socket.  GeoClue2's network-nmea
// source connects to the socket and provides the location to any Linux
// application (Organic Maps, GNOME Maps, …).
//
// Optionally also creates a pty + symlink for gpsd (when --gps is given).
class GpsFeed {
  int masterFd = -1;
  std::string linkPath;
  std::string ptyPath;

  int serverFd = -1;
  std::string socketPath;
  std::vector<int> clients;

  // Optional CSV log of the received fixes (enabled with --gps-log).
  std::ofstream csvLog;

  bool enabled_ = false;

  // Previous fix, used to derive speed/course when the car does not supply
  // them (many head units omit the speed/course fields in the GPS fix).
  bool hasPrevFix_ = false;
  double prevLat_ = 0.0;
  double prevLon_ = 0.0;
  std::time_t prevTime_ = 0;

  void writeNmea(const std::string &sentence);
  void acceptClients();
  static std::string checksum(const std::string &body);

public:
  GpsFeed() = default;
  ~GpsFeed();
  GpsFeed(const GpsFeed &) = delete;
  GpsFeed &operator=(const GpsFeed &) = delete;

  // Creates the pty and a symlink at `link` pointing to it.
  // Returns false (and prints an error) if creation failed.
  bool open(const std::string &link);

  // Creates a Unix domain socket server at `path` that GeoClue2 connects to.
  bool openSocket(const std::string &path);

  // Appends every received location fix as a CSV row to `path`
  // (columns: utc,latitude,longitude,accuracy_m,altitude_m,speed_mps,
  // bearing_deg).  A header row is written when the file is empty.
  bool openCsvLog(const std::string &path);

  bool enabled() const { return enabled_; }
  const std::string &pty() const { return ptyPath; }
  const std::string &link() const { return linkPath; }

  // Pushes a location fix as GPGGA/GPRMC sentences to all outputs.
  // latDeg/lonDeg are decimal degrees, speed in m/s, bearing in degrees,
  // altitude in meters, accuracy in meters (set to 0 / NAN if unknown).
  void onLocationFix(double latDeg, double lonDeg, double accuracy,
                     double altitude, double speedMps, double bearingDeg);
};