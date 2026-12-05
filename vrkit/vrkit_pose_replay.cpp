// vrkit - pose replay from a recorder .csv (see vrkit_pose_replay.h).
#include "vrkit_pose_replay.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace vrkit {
namespace {
using record::Pose;

Pose Mul(const Pose& a, const Pose& b) {   // orientation a*b, position ignored
    Pose r;
    r.qw = a.qw * b.qw - a.qx * b.qx - a.qy * b.qy - a.qz * b.qz;
    r.qx = a.qw * b.qx + a.qx * b.qw + a.qy * b.qz - a.qz * b.qy;
    r.qy = a.qw * b.qy - a.qx * b.qz + a.qy * b.qw + a.qz * b.qx;
    r.qz = a.qw * b.qz + a.qx * b.qy - a.qy * b.qx + a.qz * b.qw;
    return r;
}
float Yaw(const Pose& q) {   // heading of -Z around +Y
    float fx = -2 * (q.qx * q.qz + q.qw * q.qy);
    float fz = -(1 - 2 * (q.qx * q.qx + q.qy * q.qy));
    return std::atan2(-fx, -fz);
}
void Lerp(const Pose& a, const Pose& b, float t, Pose& o) {
    o.px = a.px + (b.px - a.px) * t; o.py = a.py + (b.py - a.py) * t; o.pz = a.pz + (b.pz - a.pz) * t;
    float s = (a.qx * b.qx + a.qy * b.qy + a.qz * b.qz + a.qw * b.qw) < 0 ? -1.f : 1.f;
    o.qx = a.qx + (s * b.qx - a.qx) * t; o.qy = a.qy + (s * b.qy - a.qy) * t;
    o.qz = a.qz + (s * b.qz - a.qz) * t; o.qw = a.qw + (s * b.qw - a.qw) * t;
    float n = std::sqrt(o.qx * o.qx + o.qy * o.qy + o.qz * o.qz + o.qw * o.qw);
    if (n > 0) { o.qx /= n; o.qy /= n; o.qz /= n; o.qw /= n; }
}
} // namespace

bool PoseReplay::Load(const std::wstring& path, bool loop, bool relative) {
    m_rows.clear(); m_loop = loop; m_relative = relative; m_startNs = 0;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    std::map<std::string, int> col;
    char line[4096];
    if (!fgets(line, sizeof line, f)) { fclose(f); return false; }
    {
        int i = 0;
        for (char* p = strtok(line, ",\r\n"); p; p = strtok(nullptr, ",\r\n")) col[p] = i++;
    }
    auto C = [&](const char* n) { auto it = col.find(n); return it == col.end() ? -1 : it->second; };
    const int tI = C("t_ms");
    if (tI < 0) { fclose(f); return false; }
    const char* pn[4] = {"head", "l", "r", "rend"};
    int pI[3][7];
    const char* comp[7] = {"px", "py", "pz", "qx", "qy", "qz", "qw"};
    for (int k = 0; k < 3; ++k) for (int c = 0; c < 7; ++c) { char n[32]; snprintf(n, 32, "%s_%s", pn[k], comp[c]); pI[k][c] = C(n); }
    int fI[2][4];
    const char* fc[4] = {"l", "r", "u", "d"};
    for (int e = 0; e < 2; ++e) for (int c = 0; c < 4; ++c) { char n[32]; snprintf(n, 32, "%s_fov_%s", e ? "r" : "l", fc[c]); fI[e][c] = C(n); }
    int bI = C("pad_buttons"), lxI = C("pad_lx"), lyI = C("pad_ly"), rxI = C("pad_rx"), ryI = C("pad_ry"), ltI = C("pad_lt"), rtI = C("pad_rt");

    std::vector<const char*> v;
    while (fgets(line, sizeof line, f)) {
        v.clear();
        for (char* p = line;;) {
            v.push_back(p);
            char* c = strchr(p, ',');
            if (!c) break;
            *c = 0; p = c + 1;
        }
        auto D = [&](int i) { return i >= 0 && i < (int)v.size() ? atof(v[i]) : 0.0; };
        R r{};
        r.t = D(tI);
        record::Pose* ps[3] = {&r.head, &r.eye[0], &r.eye[1]};
        for (int k = 0; k < 3; ++k) {
            float* x = &ps[k]->px;
            for (int c = 0; c < 7; ++c) x[c] = (float)D(pI[k][c]);
        }
        for (int e = 0; e < 2; ++e) { float* x = &r.fov[e].left; for (int c = 0; c < 4; ++c) x[c] = (float)D(fI[e][c]); }
        if (bI >= 0 && bI < (int)v.size()) {
            r.pad.buttons = (uint16_t)strtoul(v[bI], nullptr, 0);
            r.pad.lx = (int16_t)D(lxI); r.pad.ly = (int16_t)D(lyI); r.pad.rx = (int16_t)D(rxI); r.pad.ry = (int16_t)D(ryI);
            r.pad.lt = (uint8_t)D(ltI); r.pad.rt = (uint8_t)D(rtI); r.pad.valid = true;
        }
        if (!m_rows.empty() && r.t < m_rows.back().t) continue;
        m_rows.push_back(r);
    }
    fclose(f);
    return !m_rows.empty();
}

bool PoseReplay::At(int64_t ns, Sample& out, const record::Pose* live) {
    if (m_rows.empty()) return false;
    if (!m_startNs) {
        m_startNs = ns;
        const Pose& r0 = m_rows.front().head;
        if (m_relative) {
            float yr = Yaw(r0);
            float yl = live ? Yaw(*live) : 0.0f;
            m_yaw = yl - yr;
            m_anchor = live ? *live : Pose{0, r0.py, 0, 0, 0, 0, 1};
        }
    }
    double t = double(ns - m_startNs) * 1e-6;
    double dur = m_rows.back().t;
    out.ended = false;
    if (t > dur) {
        if (m_loop && dur > 0) t = std::fmod(t, dur);
        else { t = dur; out.ended = true; }
    }
    size_t hi = std::upper_bound(m_rows.begin(), m_rows.end(), t, [](double x, const R& r) { return x < r.t; }) - m_rows.begin();
    size_t lo = hi ? hi - 1 : 0;
    if (hi >= m_rows.size()) hi = m_rows.size() - 1;
    const R& a = m_rows[lo];
    const R& b = m_rows[hi];
    float k = (b.t > a.t) ? float((t - a.t) / (b.t - a.t)) : 0.0f;
    k = std::clamp(k, 0.0f, 1.0f);
    Lerp(a.head, b.head, k, out.head);
    for (int e = 0; e < 2; ++e) {
        Lerp(a.eye[e], b.eye[e], k, out.eye[e]);
        out.fov[e] = a.fov[e];
    }
    out.pad = a.pad;
    out.row = lo;
    out.tMs = t;
    if (m_relative) {
        const Pose& r0 = m_rows.front().head;
        float s = std::sin(m_yaw * 0.5f), c = std::cos(m_yaw * 0.5f);
        Pose qy{0, 0, 0, 0, s, 0, c};
        float cy = std::cos(m_yaw), sy = std::sin(m_yaw);
        Pose* ps[3] = {&out.head, &out.eye[0], &out.eye[1]};
        for (Pose* p : ps) {
            float dx = p->px - r0.px, dy = p->py - r0.py, dz = p->pz - r0.pz;
            // rotate (dx, dz) about +Y by m_yaw
            float rx = cy * dx + sy * dz, rz = -sy * dx + cy * dz;
            Pose q = Mul(qy, *p);
            q.px = m_anchor.px + rx; q.py = m_anchor.py + dy; q.pz = m_anchor.pz + rz;
            *p = q;
        }
    }
    return true;
}

} // namespace vrkit
