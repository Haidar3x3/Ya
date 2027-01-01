#include "bedrock_lod/lod_data.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace bedrock_lod {

int DataColumn::topOpaqueY() const noexcept {
    for (const auto& pt : spans) {
        if (pt.isOpaque()) return pt.maxY();
    }
    return kMinWorldY;
}

int DataColumn::topWaterY() const noexcept {
    for (const auto& pt : spans) {
        if (pt.isWater()) return pt.maxY();
    }
    return kMinWorldY;
}

const FullDataPoint* DataColumn::topOpaque() const noexcept {
    for (const auto& pt : spans) {
        if (pt.isOpaque()) return &pt;
    }
    return nullptr;
}

const FullDataPoint* DataColumn::topWater() const noexcept {
    for (const auto& pt : spans) {
        if (pt.isWater()) return &pt;
    }
    return nullptr;
}

void LodSectionData::recomputeBounds() noexcept {
    minY = kMaxWorldY;
    maxY = kMinWorldY;
    hasWater = false;
    for (const auto& col : columns) {
        for (const auto& sp : col.spans) {
            if (sp.isEmpty()) continue;
            minY = std::min(minY, static_cast<int32_t>(sp.minY()));
            maxY = std::max(maxY, static_cast<int32_t>(sp.maxY()));
            if (sp.isWater()) hasWater = true;
        }
    }
    if (minY > maxY) {
        minY = 0;
        maxY = 0;
    }
}

size_t LodSectionData::estimateMemoryBytes() const noexcept {
    const size_t treeBytes = trees.capacity() * sizeof(trees::Instance);
    size_t total = sizeof(LodSectionData);
    for (const auto& col : columns) {
        total += col.heapBytes();
    }
    return treeBytes + total;
}

DataColumn mergeColumns2x2(
    const DataColumn& c00,
    const DataColumn& c10,
    const DataColumn& c01,
    const DataColumn& c11)
{
    const std::array<const DataColumn*, 4> inputs = {&c00, &c10, &c01, &c11};
    DataColumn merged;

    // 1. Aggregate top water layer if at least one child contains water.
    int waterCount = 0;
    int waterMinSum = 0;
    int waterMaxSum = 0;
    int wr = 0, wg = 0, wb = 0;
    int wBlockL = 0, wSkyL = 0;

    for (const auto* col : inputs) {
        if (!col) continue;
        if (const auto* w = col->topWater()) {
            ++waterCount;
            waterMinSum += w->minY();
            waterMaxSum += w->maxY();
            wr += w->r();
            wg += w->g();
            wb += w->b();
            wBlockL = std::max<int>(wBlockL, w->blockLight());
            wSkyL   = std::max<int>(wSkyL, w->skyLight());
        }
    }

    // 2. Aggregate top opaque solid surface layer first so shoreline clamping stays non-coplanar.
    int solidCount = 0;
    int solidMaxSum = 0;
    int solidMin = kMaxWorldY;
    int sr = 0, sg = 0, sb = 0;
    int sBlockL = 0, sSkyL = 0;
    int maxSolidY = kMinWorldY;

    for (const auto* col : inputs) {
        if (!col) continue;
        if (const auto* s = col->topOpaque()) {
            ++solidCount;
            solidMaxSum += s->maxY();
            maxSolidY = std::max(maxSolidY, s->maxY());
            solidMin = std::min(solidMin, s->minY());
            sr += s->r();
            sg += s->g();
            sb += s->b();
            sBlockL = std::max<int>(sBlockL, s->blockLight());
            sSkyL   = std::max<int>(sSkyL, s->skyLight());
        }
    }

    int blendedTop = kMinWorldY;
    if (solidCount > 0) {
        // Weighted height blend slightly favors ridge peaks to preserve mountain silhouettes.
        const float meanTop = static_cast<float>(solidMaxSum) / static_cast<float>(solidCount);
        blendedTop = static_cast<int>(std::lround(meanTop * 0.72f + static_cast<float>(maxSolidY) * 0.28f));
    }

    for (const auto* col : inputs) {
        if (!col) continue;
        if (!merged.groundTex && col->topOpaque()) merged.groundTex = col->groundTex;
        if (!merged.leafTex) merged.leafTex = col->leafTex;
        if (!merged.decorTex) merged.decorTex = col->decorTex;
    }

    // Preserve water strictly above solid bed (never coplanar Y) to avoid shoreline Z-fighting.
    bool emittedWater = false;
    int avgWaterMax = kMinWorldY;
    if (waterCount > 0) {
        avgWaterMax = (waterMaxSum + waterCount / 2) / waterCount;
        const int avgWaterMin = std::min(avgWaterMax - 1, (waterMinSum + waterCount / 2) / waterCount);
        const int avgSolidMax = (solidCount > 0) ? ((solidMaxSum + solidCount / 2) / solidCount) : avgWaterMin;
        if (solidCount == 0 || avgWaterMax > blendedTop || (waterCount >= 2 && avgWaterMax >= avgSolidMax)) {
            emittedWater = true;
            if (solidCount > 0 && blendedTop >= avgWaterMax) {
                blendedTop = avgWaterMax - 1;
            }
            merged.spans.push_back(FullDataPoint::make(
                static_cast<uint8_t>(wr / waterCount),
                static_cast<uint8_t>(wg / waterCount),
                static_cast<uint8_t>(wb / waterCount),
                avgWaterMin,
                std::max(1, avgWaterMax - avgWaterMin),
                BlockMaterialClass::Water,
                static_cast<uint8_t>(wBlockL),
                static_cast<uint8_t>(wSkyL)));
        }
    }

    if (solidCount > 0) {
        if (emittedWater && blendedTop >= avgWaterMax) {
            blendedTop = avgWaterMax - 1;
        }
        const int baseMin = std::min(solidMin, blendedTop - 1);
        merged.spans.push_back(FullDataPoint::make(
            static_cast<uint8_t>(sr / solidCount),
            static_cast<uint8_t>(sg / solidCount),
            static_cast<uint8_t>(sb / solidCount),
            baseMin,
            std::max(1, blendedTop - baseMin),
            BlockMaterialClass::OpaqueSolid,
            static_cast<uint8_t>(sBlockL),
            static_cast<uint8_t>(sSkyL)));
    }

    // 3. Preserve notable overhang / foliage layer if distinct from top solid.
    int subCount = 0;
    int subMaxSum = 0;
    int subMinSum = 0;
    int fr = 0, fg = 0, fb = 0;
    int fBlockL = 0, fSkyL = 0;
    for (const auto* col : inputs) {
        if (!col) continue;
        for (const auto& sp : col->spans) {
            if (sp.material() == BlockMaterialClass::Foliage || sp.material() == BlockMaterialClass::Translucent) {
                ++subCount;
                subMaxSum += sp.maxY();
                subMinSum += sp.minY();
                fr += sp.r();
                fg += sp.g();
                fb += sp.b();
                fBlockL = std::max<int>(fBlockL, sp.blockLight());
                fSkyL   = std::max<int>(fSkyL, sp.skyLight());
                break;
            }
        }
    }
    if (subCount >= 3) {
        const int avgMin = subMinSum / subCount;
        const int avgMax = std::max(avgMin + 1, subMaxSum / subCount);
        // Insert sorted top-down.
        FullDataPoint foliage = FullDataPoint::make(
            static_cast<uint8_t>(fr / subCount),
            static_cast<uint8_t>(fg / subCount),
            static_cast<uint8_t>(fb / subCount),
            avgMin,
            avgMax - avgMin,
            BlockMaterialClass::Foliage,
            static_cast<uint8_t>(fBlockL),
            static_cast<uint8_t>(fSkyL));
        auto it = std::find_if(merged.spans.begin(), merged.spans.end(),
                               [&](const FullDataPoint& p) { return foliage.maxY() >= p.maxY(); });
        merged.spans.insert(it, foliage);
    }

    return merged;
}

LodSectionData downsampleToParent(
    const SectionPos& parentPos,
    const std::array<const LodSectionData*, 4>& children)
{
    LodSectionData parent;
    parent.pos = parentPos;
    uint64_t maxRev = 1;
    for (const auto* ch : children) {
        if (ch) maxRev = std::max(maxRev, ch->revision);
    }
    parent.revision = maxRev;

    // Each child covers 8x8 parent columns (half of 16x16 per axis).
    // Child index: 0=(0,0), 1=(1,0), 2=(0,1), 3=(1,1).
    constexpr int kHalf = kSectionCells / 2;
    for (int px = 0; px < kSectionCells; ++px) {
        const int cxQuad = (px < kHalf) ? 0 : 1;
        const int lxBase = (px - cxQuad * kHalf) * 2;
        for (int pz = 0; pz < kSectionCells; ++pz) {
            const int czQuad = (pz < kHalf) ? 0 : 1;
            const int lzBase = (pz - czQuad * kHalf) * 2;
            const LodSectionData* ch = children[czQuad * 2 + cxQuad];
            if (!ch) continue;
            parent.at(px, pz) = mergeColumns2x2(
                ch->at(lxBase,     lzBase),
                ch->at(lxBase + 1, lzBase),
                ch->at(lxBase,     lzBase + 1),
                ch->at(lxBase + 1, lzBase + 1));
        }
    }
    parent.recomputeBounds();
    return parent;
}

} // namespace bedrock_lod
