// vrkit - replays the head motion (and pad input) of a recording's .csv on the test PC, so the user's exact
// motion can be re-created on the null headset (config key DebugPoseReplay = <path to .csv>).
//
//   static vrkit::PoseReplay g_replay;                    // once: g_replay.Load(L"...\\rec_x.csv")
//   // wherever the mod reads head / eye poses (after xrLocateViews, before ApplyFakeHead):
//   vrkit::PoseReplay::Sample s;
//   if (g_replay.Loaded() && g_replay.At(displayTimeNs, s)) {
//       for (int e = 0; e < 2; ++e) { views[e].pose = ToXr(s.eye[e]); views[e].fov = ToXr(s.fov[e]); }   // optional fov
//   }
//
// Time sync: the first call to At() maps to the first row (t_ms = 0); later calls follow the clock of the
// display times passed in. loop = true restarts at the end; otherwise the last row is held.
// Poses: by default RELATIVE to the recording's first head pose, re-anchored on the live head pose at the
// first call (yaw only, keeps the test PC's standing height): the motion is the user's, the start pose is
// the test PC's. relative = false replays the absolute poses of the file.
// Pad: s.pad holds the recorded pad state for that moment (feed it to the mod's fake-pad path).
#pragma once
#include "vrkit_record.h"
#include <string>
#include <vector>

namespace vrkit {

class PoseReplay {
public:
    struct Sample {
        record::Pose head, eye[2];
        record::Fov fov[2];
        record::Pad pad;
        uint64_t row = 0;           // index of the row at or before this time
        double tMs = 0;             // time in the recording
        bool ended = false;         // past the last row (not looping)
    };
    bool Load(const std::wstring& csvPath, bool loop = true, bool relative = true);
    bool Loaded() const { return !m_rows.empty(); }
    size_t Rows() const { return m_rows.size(); }
    double DurationMs() const { return m_rows.empty() ? 0 : m_rows.back().t; }
    // live = the live head pose at this time (used once, at the first call, for the relative anchor).
    bool At(int64_t displayTimeNs, Sample& out, const record::Pose* live = nullptr);
    void Restart() { m_startNs = 0; }

private:
    struct R { double t; record::Pose head, eye[2]; record::Fov fov[2]; record::Pad pad; };
    std::vector<R> m_rows;
    bool m_loop = true, m_relative = true;
    int64_t m_startNs = 0;
    record::Pose m_anchor;          // transform: recorded first head -> live first head (yaw + position)
    float m_yaw = 0;
};

} // namespace vrkit
