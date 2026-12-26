#version 300 es
precision highp float;

// Mobile 16-byte PackedLodVertex layout (matches PackedLodVertex in types.hpp)
layout(location = 0) in vec3 aPos;          // int16 x, y, z (section-local block coords)
layout(location = 1) in vec4 aColor;        // ubyte4 normalized r, g, b, a
layout(location = 2) in uint aFlagsNormal;  // bits 0..2 = FaceDir, bit 6 = water, bit 7 = skirt
layout(location = 3) in uint aLight;        // (skyLight << 4) | blockLight
layout(location = 4) in float aAo;          // ubyte normalized ambient occlusion

uniform mat4 uViewProj;
uniform vec3 uSectionOffset; // cameraPos-relative section origin (CPU double->float precision)
uniform float uSkyBrightness;

out vec4 vColor;
out float vViewDist;
out float vWaterFlag;
out float vSkirtFlag;

void main() {
    vec3 relPos = aPos + uSectionOffset;
    gl_Position = uViewProj * vec4(relPos, 1.0);
    vViewDist = length(relPos.xz);

    uint faceDir = aFlagsNormal & 7u;
    vWaterFlag = ((aFlagsNormal & 64u) != 0u) ? 1.0 : 0.0;
    vSkirtFlag = ((aFlagsNormal & 128u) != 0u) ? 1.0 : 0.0;

    // Classic Minecraft directional face shading (matches Bedrock visual language).
    float shade = 1.0;
    if (faceDir == 0u)      shade = 0.50; // Down
    else if (faceDir == 1u) shade = 1.00; // Up
    else if (faceDir == 2u || faceDir == 3u) shade = 0.80; // N / S
    else                    shade = 0.65; // W / E

    float skyL   = float((aLight >> 4u) & 15u) / 15.0;
    float blockL = float(aLight & 15u) / 15.0;
    float level  = max(skyL * uSkyBrightness, blockL);
    // Vanilla lightmap approximation: 0.04 + 0.96 * 0.8^(15 * (1 - level))
    float lightCurve = 0.04 + 0.96 * pow(0.8, 15.0 * (1.0 - level));

    float skirtDim = (vSkirtFlag > 0.5) ? 0.92 : 1.0;
    vec3 litRgb = aColor.rgb * (shade * lightCurve * aAo * skirtDim);
    vColor = vec4(litRgb, aColor.a);
}
