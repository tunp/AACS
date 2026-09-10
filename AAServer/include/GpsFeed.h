// Distributed under GPLv3 only as specified in repository's root LICENSE file

#pragma once

#include <cstdint>
#include <string>

// Exposes the car GPS position received over the Android Auto sensor channel
// as a virtual serial (pty) device emitting NMEA sentences. Point gpsd at the
// device exposed through `link` and GeoClue2's built-in gpsd source will pick
// up the location for any Linux application.
class GpsFeed {
  int masterFd = -1;
  std::string linkPath;
  std::string ptyPath;
  bool enabled_ = false;

  void writeNmea(const std::string &sentence);
  static std::string checksum(const std::string &body);

public:
  GpsFeed() = default;
  ~GpsFeed();
  GpsFeed(const GpsFeed &) = delete;
  GpsFeed &operator=(const GpsFeed &) = delete;

  // Creates the pty and a symlink at `link` pointing to it.
  // Returns false (and prints an error) if creation failed.
  bool open(const std::string &link);

  bool enabled() const { return enabled_; }
  const std::string &pty() const { return ptyPath; }
  const std::string &link() const { return linkPath; }

  // Pushes a location fix to the pty as GPGGA/GPRMC sentences.
  // latDeg/lonDeg are decimal degrees, speed in m/s, bearing in degrees,
  // altitude in meters, accuracy in meters (set to 0 / NAN if unknown).
  void onLocationFix(double latDeg, double lonDeg, double accuracy,
                     double altitude, double speedMps, double bearingDeg);
};