// SpriteCard: port of spritecard_vsxx.fxc and spritecard_ps2x.fxc, the shader of every particle system.
//
// Static combos (compile-time defines): DUALSEQUENCE, EXTRACTGREENALPHA, ZOOM_ANIMATE_SEQ2 and ORIENTATION
// (vertex shader), SEQUENCE_BLEND_MODE, COLORRAMP and DEPTHBLEND (pixel shader). ADDBASETEXTURE2, ADDSELF, ANIMBLEND
// and the maximum luminance frame blends of the stock combos are material constants here: their branches are
// uniform and compute what the stock combos compute.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_common.hlsli"

ConstantBuffer<SpriteCardMaterial> g_material : register(b2);
Texture2D<float4> g_baseTexture : register(t0);
Texture2D<float4> g_rampTexture : register(t1);
Texture2D<float4> g_depthTexture : register(t2);
SamplerState g_baseSampler : register(s0);
SamplerState g_rampSampler : register(s1);
SamplerState g_depthSampler : register(s2);

struct VsInput
{
    float4 tint : COLOR0;
    float3 position : POSITION;
    float4 texCoord0 : TEXCOORD0;   // the frame's bounds in the sheet: xy and zw are the opposite corners
    float4 texCoord1 : TEXCOORD1;   // the next frame
    float4 parms : TEXCOORD2;       // x frame blend, y rotation, z radius, w yaw
    float2 cornerId : TEXCOORD3;    // 0,0 1,0 1,1 0,1
    float4 texCoord2 : TEXCOORD4;   // the second texture's bounds
#if DUALSEQUENCE
    float4 seq2TexCoord0 : TEXCOORD5;
    float4 seq2TexCoord1 : TEXCOORD6;
    float4 parms1 : TEXCOORD7;      // x blend of the second sequence's frames
#endif
};

struct VsOutput
{
    float4 position : SV_Position;
    float2 texCoord0 : TEXCOORD0;
    float2 texCoord1 : TEXCOORD1;
    float4 color : TEXCOORD2;
    float4 blendFactor0 : TEXCOORD3;
    float2 texCoord2 : TEXCOORD4;
    float4 blendFactor1 : TEXCOORD5;
    float2 seq2TexCoord0 : TEXCOORD6;
    float2 seq2TexCoord1 : TEXCOORD7;
    float4 screenPos : TEXCOORD8;
};

#if ZOOM_ANIMATE_SEQ2
// spritecard_vsxx.fxc getlerpscaled and its two users: zoom the second sequence's frames over their lifetime.
float ZoomedCorner(float corner, float scaleStart, float scaleEnd, float time)
{
    float centered = 2.0f * (corner - 0.5f);
    centered *= lerp(scaleStart, scaleEnd, time);
    return 0.5f + 0.5f * centered;
}
#endif

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    const float4 sizeLimits = g_material.sizeLimits;
    const float startFade = sizeLimits.z, endFade = sizeLimits.w;

    float4 tint = float4(GammaToLinear(v.tint.rgb), v.tint.a);

    float2 yaw;
    sincos(v.parms.w, yaw.y, yaw.x);
    float2 rotation;
    sincos(v.parms.y, rotation.y, rotation.x);

    float2 corner = 2.0f * v.cornerId - 1.0f;
    float x1 = dot(corner, rotation);
    float y1 = rotation.x * corner.y - rotation.y * corner.x;

    float3 worldPos = mul(float4(v.position, 1.0f), g_object.world).xyz;
    float radius = v.parms.z;
    float3 toPoint = worldPos - g_frame.eyePosWaterZ.xyz;
    float eyeDistance = length(toPoint);
    radius = max(radius, sizeLimits.x * eyeDistance);

    if (radius > startFade * eyeDistance)
    {
        if (radius > endFade * eyeDistance)
        {
            tint = 0;
            radius = 0;
        }
        else
        {
            tint *= 1 - (radius - startFade * eyeDistance) / (endFade * eyeDistance - startFade * eyeDistance);
        }
    }

    float farFade = 1 - min(1, max(0, (eyeDistance - g_material.distanceFade.x) * g_material.distanceFade.y));
    tint *= farFade;
    if (farFade <= 0)
        radius = 0;

    radius = min(radius, sizeLimits.y * eyeDistance);

    float4 projPos;
#if ORIENTATION == 0
    // Screen aligned: the offset is built in view space and brought to world space along the view's axes.
    float3 disp = float3(-x1, y1, 0);
    float rotatedX = disp.x * yaw.x + disp.z * yaw.y;
    disp.z = disp.z * yaw.x - disp.x * yaw.y;
    disp.x = rotatedX;
    float3 offset = disp.x * g_frame.viewAxes[0].xyz + disp.y * g_frame.viewAxes[1].xyz + disp.z * g_frame.viewAxes[2].xyz;
    projPos = mul(float4(worldPos + offset * radius, 1.0f), g_frame.viewProj);
#elif ORIENTATION == 1
    // Aligned with the z axis, turning to the eye
    if (eyeDistance > radius / 2)
    {
        float3 up = float3(0, 0, 1);
        float3 right = normalize(cross(up, toPoint));
        float rotatedX = right.x * yaw.x + right.y * yaw.y;
        right.y = right.y * yaw.x - right.x * yaw.y;
        right.x = rotatedX;

        worldPos += (x1 * radius) * right;
        worldPos.z += (y1 * radius) * up.z;
        if (eyeDistance < radius * 2)
            tint *= smoothstep(radius / 2, radius, eyeDistance);
    }
    projPos = mul(float4(worldPos, 1.0f), g_frame.viewProj);
#else
    // Parallel to the ground; this orientation does not use the faded radius
    float3 placed = v.position + v.parms.z * float3(y1, x1, 0);
    projPos = mul(mul(float4(placed, 1.0f), g_object.world), g_frame.viewProj);
#endif

    VsOutput o;
    o.position = projPos;
    o.blendFactor0 = float4(v.parms.x, 0, 0, 0);
    o.texCoord0 = float2(lerp(v.texCoord0.z, v.texCoord0.x, v.cornerId.x), lerp(v.texCoord0.w, v.texCoord0.y, v.cornerId.y));
    o.texCoord1 = float2(lerp(v.texCoord1.z, v.texCoord1.x, v.cornerId.x), lerp(v.texCoord1.w, v.texCoord1.y, v.cornerId.y));
    o.texCoord2 = float2(lerp(v.texCoord2.z, v.texCoord2.x, v.cornerId.x), lerp(v.texCoord2.w, v.texCoord2.y, v.cornerId.y));

    o.seq2TexCoord0 = 0;
    o.seq2TexCoord1 = 0;
#if DUALSEQUENCE
    float2 oldCorner = v.cornerId;
    float2 newCorner = v.cornerId;
#if ZOOM_ANIMATE_SEQ2
    const float zoomStart = g_material.zoom.x, zoomEnd = g_material.zoom.y;
    oldCorner = float2(ZoomedCorner(v.cornerId.x, zoomStart, zoomEnd, v.parms1.x), ZoomedCorner(v.cornerId.y, zoomStart, zoomEnd, v.parms1.x));
    newCorner = float2(ZoomedCorner(v.cornerId.x, 1.0f, zoomStart, v.parms1.x), ZoomedCorner(v.cornerId.y, 1.0f, zoomStart, v.parms1.x));
#endif
    o.seq2TexCoord0 = lerp(v.seq2TexCoord0.zw, v.seq2TexCoord0.xy, oldCorner);
    o.seq2TexCoord1 = lerp(v.seq2TexCoord1.zw, v.seq2TexCoord1.xy, newCorner);
    o.blendFactor0.z = v.parms1.x;
#endif

    o.blendFactor1 = float4(0, 0, 0, 0);
#if EXTRACTGREENALPHA
    // The frame blend of a grey scale sheet that keeps two frames in the green and alpha channels
    if (v.parms.x < 0.25f)
    {
        o.blendFactor0.a = v.parms.x * 2 + 0.5f;
        o.blendFactor0.g = 1 - o.blendFactor0.a;
    }
    else if (v.parms.x < 0.75f)
    {
        o.blendFactor1.g = v.parms.x * 2 - 0.5f;
        o.blendFactor0.a = 1 - o.blendFactor1.g;
    }
    else
    {
        o.blendFactor1.a = v.parms.x * 2 - 1.5f;
        o.blendFactor1.g = 1 - o.blendFactor1.a;
    }
#endif

    // Where the card is on the screen, for the soft particle depth read
    float2 screenPos = float2(projPos.x, -projPos.y);
    screenPos = (screenPos + projPos.w) * 0.5f;
    screenPos = screenPos * g_frame.viewport.xy + projPos.w * g_frame.viewport.zw;
    o.screenPos = float4(screenPos, projPos.z, projPos.w);

    o.color = tint;
    return o;
}

// common_ps_fxc.h DepthFeathering, the PC branch: the scene depth is the alpha of the frame buffer.
float DepthFeathering(float2 screenPos, float projZ, float scale)
{
    float sceneDepth = g_depthTexture.Sample(g_depthSampler, screenPos).a;
    float spriteDepth = DepthToDestAlpha(projZ);
    float feathered = abs(sceneDepth - spriteDepth) * scale;
    // Near the far end of the compressed depth range the comparison stops working, so the feathering fades out there.
    feathered = max(smoothstep(0.75f, 1.0f, sceneDepth), feathered);
    return saturate(feathered);
}

static const float3 kLuminanceWeights = float3(0.3f, 0.59f, 0.11f);

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
    const float4 weights = g_material.weights;
    const float additiveBlendWeight = weights.x, overbright = weights.y, additiveSelfWeight = weights.z;

    float4 baseTex0 = g_baseTexture.Sample(g_baseSampler, i.texCoord0);
    float4 baseTex1 = g_baseTexture.Sample(g_baseSampler, i.texCoord1);

    float4 blended = baseTex0;
    if (weights.w != 0.0f)
        blended = lerp(baseTex0, baseTex1, i.blendFactor0.x);

    if (g_material.luminanceBlend.x != 0.0f)
    {
        // The brighter of the two frames after their weights, instead of a blend
        float lum0 = dot(kLuminanceWeights, baseTex0.rgb * (1 - i.blendFactor0.x));
        float lum1 = dot(kLuminanceWeights, baseTex1.rgb * i.blendFactor0.x);
        blended = lum0 > lum1 ? baseTex0 : baseTex1;
    }
#if EXTRACTGREENALPHA
    else
    {
        blended = dot(baseTex0, i.blendFactor0) + dot(baseTex1, i.blendFactor1);
    }
#endif

#if DUALSEQUENCE
    {
        baseTex0 = g_baseTexture.Sample(g_baseSampler, i.seq2TexCoord0);
        baseTex1 = g_baseTexture.Sample(g_baseSampler, i.seq2TexCoord1);
        float4 second = lerp(baseTex0, baseTex1, i.blendFactor0.z);
        if (g_material.luminanceBlend.y != 0.0f)
        {
            // The stock shader weighs this pick with the first sequence's blend factor
            float lum0 = dot(kLuminanceWeights, baseTex0.rgb * (1 - i.blendFactor0.x));
            float lum1 = dot(kLuminanceWeights, baseTex1.rgb * i.blendFactor0.x);
            second = lum0 > lum1 ? baseTex0 : baseTex1;
        }
#if SEQUENCE_BLEND_MODE == 0
        blended = 0.5f * (blended + second);
#elif SEQUENCE_BLEND_MODE == 1
        blended.rgb = second.rgb;
#else
        blended.rgb = lerp(blended.rgb, second.rgb, second.a);
#endif
    }
#endif

#if COLORRAMP
    blended.rgb = g_rampTexture.Sample(g_rampSampler, float2(blended.r, blended.g)).rgb;
#endif

    blended.rgb *= overbright;

#if DEPTHBLEND
    i.color.a *= DepthFeathering(i.screenPos.xy / i.screenPos.w, i.screenPos.z, g_material.distanceFade.z);
#endif

    if (additiveBlendWeight != 0.0f)
    {
        // The second texture and the premultiplied alpha of a one, one-minus-source-alpha blend
        blended.a *= i.color.a;
#if !COLORRAMP
        blended.rgb *= blended.a;
#endif
#if EXTRACTGREENALPHA
        blended.rgb += additiveBlendWeight * i.color.a * blended.rgb;
#else
        blended.rgb += overbright * additiveBlendWeight * i.color.a * g_baseTexture.Sample(g_baseSampler, i.texCoord2).rgb;
#endif
        blended.rgb *= i.color.rgb;
    }
    else if (additiveSelfWeight != 0.0f)
    {
        blended.a *= i.color.a;
        blended.rgb *= blended.a;
        blended.rgb += overbright * additiveSelfWeight * i.color.a * blended.rgb;
        blended.rgb *= i.color.rgb;
    }
    else
    {
        blended *= i.color;
    }

    float4 result = float4(blended.rgb * g_frame.lightScale.x, blended.a);
    if (g_material.common.alphaParams.w != 0.0f && result.a <= g_material.common.alphaParams.x)
        discard;
    return result;
}
