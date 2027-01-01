#pragma once
// Textured LOD keeps its geometry on the GPU; this says when it has to be built again.
#include <cmath>

namespace bedrock_lod {

struct RebuildGate {
    static constexpr double kMaxMove = 1.5;    // blocks; the shader corrects for this much
    static constexpr float  kMaxTurn = 0.996f; // cosine of about 5 degrees
    static constexpr float  kMaxPitch = 5.0f;  // degrees
    static constexpr double kMaxAgeMs = 1500.0; // fog and settings; chunk loads count as 'changed'
    static constexpr float  kFovPad = 1.2f;    // build a bit wider than the screen

    double x{0}, y{0}, z{0}, builtAt{-1.0e18};
    float fx{0}, fz{0}, pitch{0};

    bool needed(double nowMs, double cx, double cy, double cz, float forwardX, float forwardZ,
                float pitchDeg, bool changed) noexcept {
        const bool moved = (cx - x) * (cx - x) + (cy - y) * (cy - y) + (cz - z) * (cz - z) > kMaxMove * kMaxMove;
        const bool turned = forwardX * fx + forwardZ * fz < kMaxTurn || std::fabs(pitchDeg - pitch) > kMaxPitch;
        if (!changed && !moved && !turned && nowMs - builtAt < kMaxAgeMs) return false;
        x = cx, y = cy, z = cz, fx = forwardX, fz = forwardZ, pitch = pitchDeg, builtAt = nowMs;
        return true;
    }
};

} // namespace bedrock_lod
