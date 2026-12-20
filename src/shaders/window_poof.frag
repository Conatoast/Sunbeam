#version 440

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    float progress;
    float useSun;
    float isArrival;
    float mode;
    float density;
    float grainSize;
    float seed;
    vec2 winOrigin;
    vec2 winSize;
    vec2 overlaySize;
    vec2 travelDir;
};

float hash12(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

vec2 hash22(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.xx + p3.yz) * p3.zy);
}

float vnoise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    float a = hash12(i);
    float b = hash12(i + vec2(1.0, 0.0));
    float c = hash12(i + vec2(0.0, 1.0));
    float d = hash12(i + vec2(1.0, 1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

float fbm(vec2 p) {
    float v = 0.0;
    float a = 0.52;
    mat2 rot = mat2(0.80, -0.60, 0.60, 0.80);
    for (int i = 0; i < 4; ++i) {
        v += a * vnoise(p);
        p = rot * p * 2.04 + vec2(17.1, 11.7);
        a *= 0.48;
    }
    return v;
}

float sdRoundedBox(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + vec2(r);
    return length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - r;
}

float easeOutCubic(float t) {
    float u = 1.0 - clamp(t, 0.0, 1.0);
    return 1.0 - u * u * u;
}

float easeInOutCubic(float t) {
    float x = clamp(t, 0.0, 1.0);
    return x < 0.5 ? 4.0 * x * x * x : 1.0 - pow(-2.0 * x + 2.0, 3.0) * 0.5;
}

float smoothFade(float t, float peakAt) {
    float x = clamp(t, 0.0, 1.0);
    if (x < peakAt) {
        return peakAt > 0.0 ? easeOutCubic(x / peakAt) : 1.0;
    }
    float rem = max(0.001, 1.0 - peakAt);
    float u = clamp((x - peakAt) / rem, 0.0, 1.0);
    return pow(1.0 - u, 1.85);
}

// Single parallax layer of cell-jittered procedural micro-dust motes.
// Stretches subtly along `dir` when `streakAmt > 0` (wind_powder mode).
float dustLayer(vec2 p, float cellPx, float radiusPx, float keepProb, float streakAmt, vec2 dir, float phase) {
    vec2 gp = p / cellPx;
    vec2 cell = floor(gp);
    vec2 local = fract(gp) - 0.5;
    float rnd = hash12(cell + vec2(phase * 1.37, phase * 2.91));
    if (rnd > keepProb) {
        return 0.0;
    }
    vec2 jitter = (hash22(cell + vec2(phase * 3.13, phase * 0.71)) - 0.5) * 0.70;
    vec2 d = (local - jitter) * cellPx;
    vec2 perp = vec2(-dir.y, dir.x);
    float along = dot(d, dir) / (1.0 + streakAmt);
    float across = dot(d, perp);
    float dist = sqrt(along * along + across * across);
    float r = max(0.55, radiusPx * (0.65 + 0.70 * fract(rnd * 17.3)));
    float twinkle = 0.62 + 0.38 * sin(progress * 11.0 + rnd * 28.0);
    return smoothstep(r, r * 0.14, dist) * twinkle;
}

// Composite premultiplied-alpha layer over accumulator (strictly prevents white blowout).
void blendOver(inout vec3 accCol, inout float accA, vec3 srcCol, float srcA) {
    float a = clamp(srcA, 0.0, 1.0);
    float inv = 1.0 - a;
    accCol = srcCol * a + accCol * inv;
    accA = a + accA * inv;
}

void main() {
    float tRaw = clamp(progress, 0.0, 1.0);
    if (tRaw <= 0.001 || tRaw >= 0.999) {
        fragColor = vec4(0.0);
        return;
    }

    vec2 p = qt_TexCoord0 * overlaySize;

    // Smooth fade to zero before the overlay window boundary so smoke never hard-clips.
    float bMargin = 32.0;
    float bx = smoothstep(0.0, bMargin, p.x) * smoothstep(0.0, bMargin, overlaySize.x - p.x);
    float by = smoothstep(0.0, bMargin, p.y) * smoothstep(0.0, bMargin, overlaySize.y - p.y);
    float edgeWindowFade = bx * by;
    if (edgeWindowFade <= 0.002) {
        fragColor = vec4(0.0);
        return;
    }

    vec2 halfSize = max(winSize * 0.5, vec2(16.0));
    vec2 center = winOrigin + halfSize;
    vec2 rel = p - center;
    float cornerR = min(10.0, min(halfSize.x, halfSize.y) * 0.25);
    float sdf = sdRoundedBox(rel, halfSize, cornerR);

    float dirLen = length(travelDir);
    vec2 dir = dirLen > 0.001 ? (travelDir / dirLen) : vec2(1.0, 0.0);
    float isPowder = step(0.5, mode);
    float isArr = step(0.5, isArrival);
    float densClamped = clamp(density, 0.25, 3.0);
    float densBoost = clamp(0.65 + densClamped * 0.36, 0.55, 1.55);
    float sizeScale = clamp(grainSize, 0.35, 2.0);
    vec2 seedOff = vec2(seed * 0.137, seed * 0.293);

    // Normalized position along travel direction across the window [-0.5, 0.5]
    float spanProj = max(32.0, abs(dir.x) * winSize.x + abs(dir.y) * winSize.y);
    float alongWin = clamp(dot(rel, dir) / spanProj + 0.5, 0.0, 1.0);

    // Mouse-poof-matched saturated palettes (strictly layered, never additive blowout)
    vec3 colShadow  = mix(vec3(0.035, 0.020, 0.085), vec3(0.18, 0.10, 0.03), useSun);
    vec3 colDeep    = mix(vec3(0.18,  0.10,  0.36),  vec3(0.62, 0.36, 0.08), useSun);
    vec3 colMid     = mix(vec3(0.42,  0.24,  0.76),  vec3(0.92, 0.66, 0.20), useSun);
    vec3 colTendril = mix(vec3(0.64,  0.42,  0.94),  vec3(1.00, 0.85, 0.46), useSun);
    vec3 colMote    = mix(vec3(0.80,  0.68,  0.98),  vec3(1.00, 0.95, 0.76), useSun);

    // Asymmetric spatial stagger so the window peels / coalesces organically like smoke
    float lowNoise = vnoise(p * 0.0042 + seedOff);
    float sweepAmt = mix(0.18, 0.46, isPowder);
    float lag = alongWin * sweepAmt + lowNoise * 0.16;
    if (isArr > 0.5) {
        // Arrival sweeps in from the leading edge toward the trailing edge
        lag = (1.0 - alongWin) * sweepAmt * 0.65 + lowNoise * 0.14;
    }
    float localSpan = max(0.38, 1.0 - sweepAmt - 0.12);
    float lt = clamp((tRaw - lag * 0.52) / (localSpan + 0.48), 0.0, 1.0);

    // 2-pass iq-style domain-warped curl smoke field
    vec2 advP;
    float bandMask;
    float coreMask;
    float smokeDensity;
    float tendrilMask;
    float rimGlow = 0.0;
    float cornerGlint = 0.0;
    float moteEnv = 0.0;

    if (isArr < 0.5) {
        // -------------------- DEPARTURE (dissolve & billow off perimeter) --------------------
        float e = easeOutCubic(lt);
        float puffDrift = mix(110.0, 190.0, isPowder) * e;
        float liftDrift = mix(68.0, 48.0, isPowder) * e;
        advP = (p - dir * puffDrift + vec2(0.0, liftDrift)) * mix(0.0052, 0.0064, isPowder) + seedOff;

        // Asymmetric billowing lobes erupting off the border (never a uniform box outline)
        float lobeNoise = fbm(p * 0.0048 + seedOff * 1.7 + vec2(0.0, e * 0.65));
        vec2 warpQ = vec2(fbm(advP + vec2(1.7, 9.2)), fbm(advP + vec2(8.3, 2.8)));
        float smokeRaw = fbm(advP + (warpQ - 0.5) * 2.45 + vec2(0.0, e * 0.55));
        float tendrilRaw = fbm(advP * 1.62 + (warpQ - 0.5) * 2.85 + vec2(3.1, -2.4));

        // Perimeter band billows outward and softens as it dissolves
        float bandCenter = mix(6.0, 56.0, e) + (lobeNoise - 0.5) * 68.0 * (0.35 + 0.65 * e);
        float bandWidth = mix(34.0, 148.0, e) * mix(1.0, 1.28, isPowder);
        float distOff = abs(sdf - bandCenter);
        bandMask = exp(-(distOff * distOff) / max(1.0, bandWidth * bandWidth * 0.55));

        // Soft interior mist veil dissolving rapidly behind the billowing perimeter
        float insideMask = smoothstep(26.0, -90.0, sdf) * smoothstep(0.68, 0.04, e) * 0.42;
        float region = clamp(max(bandMask, insideMask), 0.0, 1.0);

        float depFade = smoothFade(lt, 0.16);
        float shadowFade = smoothFade(lt, 0.14);

        smokeDensity = smoothstep(0.24, 0.78, smokeRaw) * region * depFade * densBoost;
        coreMask = exp(-(sdf - bandCenter * 0.45) * (sdf - bandCenter * 0.45) / max(1.0, mix(26.0, 96.0, e) * mix(26.0, 96.0, e)))
                   * smoothstep(0.30, 0.76, smokeRaw) * shadowFade * 0.82;
        tendrilMask = pow(max(0.0, 1.0 - abs(2.0 * tendrilRaw - 1.0)), 2.8)
                      * region * depFade * (0.65 + 0.45 * densBoost);

        // Subtle silhouette rim breath straight off the departing window edge (0.00 -> 0.44)
        float rimT = clamp(tRaw / 0.44, 0.0, 1.0);
        float rimEnv = smoothFade(rimT, 0.14) * (1.0 - rimT);
        float rimLine = exp(-(sdf * sdf) / (5.5 + 14.0 * rimT));
        float rimAura = exp(-abs(sdf) / 22.0) * 0.24;
        rimGlow = (rimLine * 0.88 + rimAura) * rimEnv;

        moteEnv = region * smoothFade(lt, 0.18);
    } else {
        // -------------------- ARRIVAL (gather, compress tightly onto edge, crystallize) --------------------
        float pull = easeInOutCubic(lt);
        float rem = 1.0 - pull;
        float gatherDist = mix(145.0, 210.0, isPowder) * rem;
        advP = (p + dir * gatherDist + vec2(0.0, -34.0 * rem)) * mix(0.0054, 0.0066, isPowder) + seedOff + vec2(11.3, 5.7);

        float lobeNoise = fbm(p * 0.0046 + seedOff * 1.3 - vec2(0.0, rem * 0.55));
        vec2 warpQ = vec2(fbm(advP + vec2(2.3, 7.1)), fbm(advP + vec2(6.7, 3.9)));
        float smokeRaw = fbm(advP + (warpQ - 0.5) * 2.40);
        float tendrilRaw = fbm(advP * 1.65 + (warpQ - 0.5) * 2.75 + vec2(-2.7, 4.2));

        // Edge-focusing compression: wide ~155 px halo pulls down into a tight ~14 px ribbon on sdf == 0
        float bandCenter = gatherDist * 0.36 + (lobeNoise - 0.5) * 74.0 * rem;
        float bandWidth = mix(155.0, 14.0, pow(pull, 0.85)) * mix(1.0, 1.18, isPowder);
        float distOff = abs(sdf - bandCenter);
        bandMask = exp(-(distOff * distOff) / max(1.0, bandWidth * bandWidth * 0.62));

        // Soft lingering outer mist fading gracefully as window locks in
        float innerBreath = smoothstep(22.0, -68.0, sdf) * sin(clamp(lt, 0.0, 1.0) * 3.14159265) * 0.28;
        float region = clamp(max(bandMask, innerBreath), 0.0, 1.0);

        float alphaIn = smoothstep(0.0, 0.22, lt);
        float alphaOut = lt > 0.72 ? pow(clamp((1.0 - lt) / 0.28, 0.0, 1.0), 1.45) : 1.0;
        float arrFade = alphaIn * alphaOut;

        smokeDensity = smoothstep(0.24, 0.78, smokeRaw) * region * arrFade * densBoost;
        coreMask = exp(-(sdf * sdf) / max(1.0, mix(115.0, 22.0, pull) * mix(115.0, 22.0, pull)))
                   * smoothstep(0.32, 0.78, smokeRaw) * sin(clamp(lt, 0.0, 1.0) * 3.14159265) * 0.76;
        tendrilMask = pow(max(0.0, 1.0 - abs(2.0 * tendrilRaw - 1.0)), 2.8)
                      * region * arrFade * (0.72 + 0.42 * densBoost);

        // Crisp hairline rim crystallization (0.34 -> 0.88)
        float rimT = clamp((tRaw - 0.34) / 0.54, 0.0, 1.0);
        float rimEnv = sin(rimT * 3.14159265);
        float rimWidth = mix(22.0, 2.6, easeOutCubic(min(1.0, rimT * 1.4)));
        float rimLine = exp(-(sdf * sdf) / max(1.0, rimWidth));
        float rimAura = exp(-abs(sdf) / 18.0) * 0.26;
        rimGlow = (rimLine * 0.94 + rimAura) * rimEnv;

        // 4 subtle luminous corner glints locking in at the corners
        vec2 cRel = abs(rel) - halfSize;
        float cDist = length(cRel);
        cornerGlint = exp(-(cDist * cDist) / 2100.0) * rimEnv * 0.65;

        moteEnv = region * arrFade;
    }

    // 3 parallax layers of crisp GPU procedural glittering micro-dust motes
    float keepScale = clamp(densClamped / 1.5, 0.20, 2.2);
    float streakAmt = mix(0.0, 1.45, isPowder);
    float driftSign = isArr < 0.5 ? -1.0 : 1.0;
    float driftM = mix(95.0, 155.0, isPowder) * (isArr < 0.5 ? easeOutCubic(lt) : (1.0 - easeInOutCubic(lt)));
    vec2 mShift1 = dir * driftSign * driftM + vec2(0.0, 56.0 * tRaw);
    vec2 mShift2 = dir * driftSign * driftM * 0.72 + vec2(14.0 * sin(tRaw * 5.0), 40.0 * tRaw);
    vec2 mShift3 = dir * driftSign * driftM * 1.24 + vec2(-12.0 * sin(tRaw * 6.0), 74.0 * tRaw);

    float m1 = dustLayer(p + mShift1, 20.0, 1.45 * sizeScale, clamp(0.18 * keepScale, 0.03, 0.78), streakAmt, dir, 1.0 + seed * 0.01);
    float m2 = dustLayer(p + mShift2, 13.0, 1.05 * sizeScale, clamp(0.22 * keepScale, 0.04, 0.85), streakAmt * 1.2, dir, 7.0 + seed * 0.02);
    float m3 = dustLayer(p + mShift3, 30.0, 2.15 * sizeScale, clamp(0.10 * keepScale, 0.02, 0.55), streakAmt * 0.7, dir, 13.0 + seed * 0.03);
    float motes = clamp(m1 * 0.85 + m2 * 0.72 + m3 * 0.95, 0.0, 1.0) * moteEnv;

    // Gentle residual upward dust sparkles late in arrival (0.38 -> 1.00)
    if (isArr > 0.5 && tRaw > 0.38) {
        float rt = (tRaw - 0.38) / 0.62;
        float rEnv = sin(rt * 3.14159265) * exp(-abs(sdf) / 72.0);
        vec2 rShift = vec2(sin(rt * 4.2) * 10.0, 92.0 * rt);
        float mr = dustLayer(p + rShift, 18.0, 1.25 * sizeScale, clamp(0.20 * keepScale, 0.04, 0.75), 0.0, dir, 23.0 + seed * 0.04);
        motes = clamp(motes + mr * rEnv * 0.82, 0.0, 1.0);
    }

    // Strict layered premultiplied-alpha compositing (never washes out to white!)
    vec3 outCol = vec3(0.0);
    float outA = 0.0;

    // 1. Deep shadow core pooling behind smoke (mirrors mouse poof layer 1)
    blendOver(outCol, outA, colShadow, coreMask * 0.78);

    // 2. Rich billowing body smoke (deep violet/amber -> royal amethyst/molten gold)
    vec3 smokeCol = mix(colDeep, colMid, smoothstep(0.20, 0.82, smokeDensity));
    blendOver(outCol, outA, smokeCol, smokeDensity * 0.76);

    // 3. Curling luminous silk tendrils (mirrors mouse poof layer 3)
    blendOver(outCol, outA, colTendril, tendrilMask * 0.54);

    // 4. Crisp hairline rim breath / crystallization + subtle corner glints
    blendOver(outCol, outA, colTendril, rimGlow * 0.68);
    blendOver(outCol, outA, colMote, cornerGlint * 0.72);

    // 5. Glittering micro-dust motes on top
    blendOver(outCol, outA, colMote, motes * 0.92);

    float finalA = clamp(outA * edgeWindowFade * qt_Opacity, 0.0, 1.0);
    fragColor = vec4(outCol * finalA / max(outA, 0.0001), finalA);
}
