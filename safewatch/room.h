/*
 * safewatch/room.h -- Patient room monitoring data model for SafeWatch.
 */
#pragma once

#include <nanogui/common.h>
#include <nanogui/vector.h>

#include <string>
#include <vector>

namespace safewatch {

enum class RoomStatus {
    Monitoring = 0,
    Alert,
    Paused,
    Offline
};

struct RoomInfo {
    int id = 0;
    std::string patient_name;
    std::string unit;
    std::string room_number;
    std::string notes;
    RoomStatus status = RoomStatus::Monitoring;
    bool audio_muted = true;
    bool talkback_active = false;
    int feed_variant = 0;       ///< Visual framing variation for placeholder feeds
    std::string stream_url;     ///< Main (high-res) RTSP stream URL (used in Spotlight or when no substream)
    std::string substream_url;  ///< Optional low-res RTSP sub-stream URL (used in multi-tile Grid views)
    std::string admission_id;
    std::string device_id;
};

inline const char *status_label(RoomStatus s) {
    switch (s) {
    case RoomStatus::Monitoring: return "LIVE";
    case RoomStatus::Alert:      return "ALERT";
    case RoomStatus::Paused:     return "PAUSED";
    case RoomStatus::Offline:    return "OFFLINE";
    }
    return "LIVE";
}

inline const char *status_display_name(RoomStatus s) {
    switch (s) {
    case RoomStatus::Monitoring: return "Monitoring";
    case RoomStatus::Alert:      return "Alert";
    case RoomStatus::Paused:     return "Paused";
    case RoomStatus::Offline:    return "Offline";
    }
    return "Monitoring";
}

inline nanogui::Color status_color(RoomStatus s) {
    switch (s) {
    case RoomStatus::Monitoring: return nanogui::Color(52, 199, 89, 255);   // clinical green
    case RoomStatus::Alert:      return nanogui::Color(255, 69, 58, 255);   // urgent red
    case RoomStatus::Paused:     return nanogui::Color(255, 179, 64, 255);  // caution amber
    case RoomStatus::Offline:    return nanogui::Color(142, 142, 147, 255); // neutral gray
    }
    return nanogui::Color(52, 199, 89, 255);
}

inline std::string format_room_label(const std::string &room_number, bool short_prefix = true) {
    if (room_number.rfind("Room ", 0) == 0 || room_number.rfind("Rm ", 0) == 0)
        return room_number;
    return (short_prefix ? "Rm " : "Room ") + room_number;
}

inline std::vector<RoomInfo> make_sample_rooms() {
    return {
        {1, "Eleanor Vance", "ICU-North", "401",
         "High fall risk; bed exit alarm armed. Notify charge nurse immediately if attempting to stand.",
         RoomStatus::Alert, false, false, 0, "rtsp://centauri-test03.local:554/camera", "", "", ""},
        {2, "Marcus Chen", "ICU-North", "402",
         "Post-op day 1 monitoring. Quiet hours requested; redirect verbally before escalating.",
         RoomStatus::Monitoring, true, false, 1, "", "", "", ""},
        {3, "Dorothy Morales", "ICU-North", "404",
         "Continuous telemetry + IV line pull risk. Reassure by name via two-way audio.",
         RoomStatus::Monitoring, true, false, 2, "", "", "", ""},
        {4, "Arthur Pendelton", "Med-Surg 4B", "412",
         "Mild sundowning after 18:00. Keep bedside light low; alert floor RN if leaving bed.",
         RoomStatus::Monitoring, true, false, 3, "", "", "", ""},
        {5, "Hannah Okafor", "Med-Surg 4B", "415",
         "Privacy pause active during bedside physical therapy session.",
         RoomStatus::Paused, true, false, 4, "", "", "", ""},
        {6, "Robert Kowalski", "Med-Surg 4B", "418",
         "Seizure precautions; padded rails up. Log any sustained tremor activity.",
         RoomStatus::Monitoring, true, false, 5, "", "", "", ""},
        {7, "Evelyn Takahashi", "Neuro Step-Down", "305",
         "Impulsive ambulation risk; requires 1-assist walker. Remind to use call light.",
         RoomStatus::Monitoring, true, false, 6, "", "", "", ""},
        {8, "Samuel Brooks", "Neuro Step-Down", "309",
         "Camera maintenance check scheduled; standby until feed reconnects.",
         RoomStatus::Offline, true, false, 7, "", "", "", ""},
    };
}

} // namespace safewatch
