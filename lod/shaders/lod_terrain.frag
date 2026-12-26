#version 300 es
precision mediump float;

in vec4 vColor;
in float vViewDist;
in float vWaterFlag;
in float vSkirtFlag;

uniform vec2 uFadeRange;      // (fadeStartBlocks, fadeEndBlocks) near vanilla hand-off
uniform vec2 uFogRange;       // (fogStartBlocks, fogEndBlocks)
uniform vec3 uFogColor;
uniform int uEnableDither;
uniform int uIsWaterPass;

out vec4 fragColor;

// 4x4 Bayer ordered dithering threshold in [0..1) for smooth zero-alpha-test-bleed hand-off.
float bayer4x4(ivec2 p) {
    int x = p.x & 3;
    int y = p.y & 3;
    int index = y * 4 + x;
    int m[16] = int[16](
         0,  8,  2, 10,
        12,  4, 14,  6,
         3, 11,  1,  9,
        15,  7, 13,  5
    );
    return (float(m[index]) + 0.5) / 16.0;
}

void main() {
    // Near-clip transition to avoid hard square boundary against vanilla Bedrock chunks.
    if (uFadeRange.y > uFadeRange.x) {
        float fade = clamp((vViewDist - uFadeRange.x) / (uFadeRange.y - uFadeRange.x), 0.0, 1.0);
        if (fade <= 0.001) {
            discard;
        }
        if (uEnableDither != 0 && fade < 0.999) {
            if (fade < bayer4x4(ivec2(gl_FragCoord.xy))) {
                discard;
            }
        }
    }

    vec3 rgb = vColor.rgb;
    float alpha = (uIsWaterPass != 0) ? 0.72 : 1.0;

    // Slight fresnel-like distance brightening for distant water legibility.
    if (uIsWaterPass != 0) {
        float distFactor = clamp(vViewDist / max(1.0, uFogRange.y), 0.0, 1.0);
        rgb = mix(rgb, uFogColor, distFactor * 0.25);
    }

    // Smooth atmospheric fog handover.
    float fogFactor = 0.0;
    if (uFogRange.y > uFogRange.x) {
        fogFactor = clamp((vViewDist - uFogRange.x) / (uFogRange.y - uFogRange.x), 0.0, 1.0);
        // Smoothstep avoids a harsh linear fog knee at the horizon.
        fogFactor = fogFactor * fogFactor * (3.0 - 2.0 * fogFactor);
    }
    rgb = mix(rgb, uFogColor, fogFactor);

    fragColor = vec4(rgb, alpha);
}
