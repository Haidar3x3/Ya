#pragma once
// Which sections are worth building, and which chunks the game can really be drawing.
#include <cmath>

namespace bedrock_lod {

/// Deliberately generous: only drops what is far and clearly behind. Looking down or up drops
/// nothing, because the screen's corners then reach almost every direction.
inline bool sectionBehindCamera(float cx, float cz, float span, float forwardX, float forwardZ,
                                float pitchDeg, float tanHalfFovX) noexcept {
    const float dist = std::sqrt(cx * cx + cz * cz);
    if (dist <= span * 1.5f + 48.0f || std::fabs(pitchDeg) > 35.0f) return false;
    const float half = (tanHalfFovX > 0.0f ? std::atan(tanHalfFovX) : 1.05f) + 0.45f;
    if (half >= 3.0f) return false;
    const float slack = std::asin(std::fmin(1.0f, span * 0.75f / dist));
    const float angle = std::acos(std::fmax(-1.0f, std::fmin(1.0f, (cx * forwardX + cz * forwardZ) / dist)));
    return angle > half + slack;
}

/// The game stops drawing by straight-line distance, so high above the ground a chunk that is
/// "near" on the map is not on screen and its LOD has to stay.
inline bool chunkWithinGameView(float dx, float dz, float heightAboveGround, float viewBlocks) noexcept {
    const float h = heightAboveGround > 0.0f ? heightAboveGround : 0.0f;
    return dx * dx + dz * dz + h * h <= viewBlocks * viewBlocks;
}

} // namespace bedrock_lod
