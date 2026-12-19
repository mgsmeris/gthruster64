#include "eye_glint.h"

#include "lighting.h"
#include "vec_math.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>

namespace sr {

namespace {

constexpr const char* kRenderTargetName = "_rt_eyeglint";
constexpr const char* kProceduralName = "proc_eyeglint";
constexpr const char* kModelTextureGroup = "Model textures";
constexpr const char* kBlackTexture = "vgui/black";

constexpr float kInverseChannelMax = 0.003921568859368563f;     // 1 / 255 as a float
constexpr double kInverseTableMax = 0.0009775171065493646;      // 1 / 1023
constexpr double kChannelMax = 255.0;
constexpr float kTableScale = 1023.0f;
constexpr int kTableLast = 1023;
constexpr float kIntRange = 2147483648.0f;
constexpr int kIndefiniteInt = INT_MIN;                         // what cvttss2si answers for a value it cannot convert
constexpr float kQuadBefore = 2.0f, kQuadAfter = 1.0f;       // the quad spans the pixels from two before to one after the glint's whole pixel
constexpr float kClipEdge = 0.984375f;                       // one minus half a pixel of the 32 pixel target

constexpr double kGlintRadiusRatio = 0.6666666666666666;        // the glint sits on a sphere of two thirds of the eye's radius
constexpr float kHalf = 0.5f;
constexpr float kQuarter = 0.25f;
constexpr float kFalloffExponentScale = -25.0f;
constexpr float kCenterWeight = 2.2222223f;                     // the five samples: the centre by 20/9, the four corners by 4/9 over their sum
constexpr float kCornerWeight = 0.44444445f;
constexpr int kBytesPerPixel = 4;
constexpr uint32_t kOpaqueAlpha = 0xFFu << 24;
constexpr int kRedShift = 16, kGreenShift = 8;
constexpr uint32_t kChannelMask = 0xFF;

// IMaterialSystem render target allocation of stock: a texture of the size mode "RT_SIZE_NO_CHANGE"-like fixed size; the
// service hides it.

Vec3 normalizedStock(Vec3 v) {
    float components[3] = {v.x, v.y, v.z};
    normalizeLikeStock(components);
    return {components[0], components[1], components[2]};
}

// 0x180028AB0: the light at `index` as seen from `point`: the vector to it (or against its direction) and its colour times the
// distance falloff. A light that is neither point, spot nor directional leaves the vector as the previous query left it.
class LightQuery {
public:
    LightQuery(const LightDesc* lights, int count) : lights_(lights), count_(std::min(count, kMaxLocalLights)) {}

    bool at(int index, const Vec3& point) {
        if (index < 0 || index >= count_) return false;
        const LightDesc& light = lights_[index];
        switch (light.type) {
            case kLightPoint:
            case kLightSpot:
                direction = {light.position.x - point.x, light.position.y - point.y, light.position.z - point.z};
                break;
            case kLightDirectional:
                direction = {-light.direction.x, -light.direction.y, -light.direction.z};
                break;
            default:
                break;
        }
        const float falloff = localLightFalloff(light, direction);
        color = {falloff * light.color.x, falloff * light.color.y, falloff * light.color.z};
        return true;
    }

    Vec3 direction = {};
    Vec3 color = {};

private:
    const LightDesc* lights_;
    int count_;
};

float dotYxz(const Vec3& a, const Vec3& b) { return (a.y * b.y + a.x * b.x) + a.z * b.z; }
float dotXyz(const Vec3& a, const Vec3& b) { return (a.x * b.x + a.y * b.y) + a.z * b.z; }

float channelToLinear(const GlintGamma& gamma, int value) {
    if (value < 0) return 0.0f;
    if (value > 255) return 1.0f;
    return gamma.toLinear[value];
}

int linearToChannel(const GlintGamma& gamma, float linear) {
    // cvttss2si answers INT_MIN for a value outside the int range or not a number, which the clamp turns into the darkest entry.
    const float scaled = linear * kTableScale;
    int index = 0;
    if (scaled > -kIntRange && scaled < kIntRange) index = std::clamp(static_cast<int>(scaled), 0, kTableLast);
    return gamma.fromLinear[index];
}

// cvttss2si and the double precision floor stock's quad code makes of it: an out of range value or a NaN gives the indefinite integer.
int truncatedInt(float value) { return value > -kIntRange && value < kIntRange ? static_cast<int>(value) : kIndefiniteInt; }

int flooredInt(float value) {
    const double wide = value;
    return wide >= -kIntRange && wide < kIntRange ? static_cast<int>(std::floor(wide)) : kIndefiniteInt;
}

// A falloff sample: exp(-25 d^2) inside the unit distance, zero outside.
float sample(float distanceSquared) { return distanceSquared > 1.0f ? 0.0f : std::exp(distanceSquared * kFalloffExponentScale); }

}   // namespace

void buildGlintGamma(float textureGamma, GlintGamma* out) {
    for (int i = 0; i < 256; ++i) out->toLinear[i] = std::pow(static_cast<float>(i) * kInverseChannelMax, textureGamma);
    const double exponent = 1.0 / static_cast<double>(textureGamma);
    for (int i = 0; i < 1024; ++i) out->fromLinear[i] = static_cast<int>(std::pow(static_cast<double>(i) * kInverseTableMax, exponent) * kChannelMax);
}

int buildGlintList(const EyeFrame& eye, float eyeRadius, const ViewState& view, const LightDesc* lights, int lightCount, GlintDot* out, int maxCount) {
    const Vec3 toView = normalizedStock({view.origin.x - eye.origin.x, view.origin.y - eye.origin.y, view.origin.z - eye.origin.z});

    // The glint sits on a sphere inside the eyeball; `offset` is how far along the eye's forward vector the sphere's centre
    // lies, and `edge` the cosine of the angle at which a light stops lighting the front of the eyeball.
    const float halfRadius = eyeRadius * kHalf;
    const float sphereRadius = static_cast<float>(static_cast<double>(eyeRadius) * kGlintRadiusRatio);
    const float outerRatio = halfRadius / eyeRadius;
    const float edge = std::sqrt(1.0f - outerRatio * outerRatio);
    const float innerRatio = halfRadius / sphereRadius;
    const float offset = edge * eyeRadius - std::sqrt(1.0f - innerRatio * innerRatio) * sphereRadius;

    const Vec3 shift = {offset * eye.forward.x, offset * eye.forward.y, offset * eye.forward.z};
    const float shiftRight = (shift.y * view.right.y + shift.x * view.right.x) + shift.z * view.right.z;
    const float shiftUp = (shift.y * view.up.y + shift.x * view.up.x) + shift.z * view.up.z;
    const Vec3 glintOrigin = {shift.x + eye.origin.x, shift.y + eye.origin.y, shift.z + eye.origin.z};

    LightQuery query(lights, lightCount);
    int count = 0;
    int index = 0;
    bool present = query.at(index, glintOrigin);
    while (present) {
        query.direction = normalizedStock(query.direction);
        if (dotYxz(query.direction, eye.forward) > 0.0f) {
            const Vec3 halfway = normalizedStock({query.direction.x + toView.x, query.direction.y + toView.y, query.direction.z + toView.z});
            const float right = dotXyz(halfway, view.right);
            const float up = dotXyz(halfway, view.up);
            out[count++] = {right * sphereRadius + shiftRight, up * sphereRadius + shiftUp, {query.color.x, query.color.y, query.color.z}};
            if (count >= maxCount) return maxCount;

            // The same light as seen from the eye's centre lights a second spot on the rim when it is well off the forward axis.
            if (query.at(index, eye.origin)) {
                query.direction = normalizedStock(query.direction);
                if (!(dotYxz(query.direction, eye.forward) >= edge)) {
                    out[count++] = {right * eyeRadius, up * eyeRadius, {query.color.x, query.color.y, query.color.z}};
                    if (count >= maxCount) return maxCount;
                }
            }
        }
        present = query.at(++index, glintOrigin);
    }
    return count;
}

void drawGlint(const GlintSurface& surface, const GlintGamma& gamma, float x, float y, const float color[3]) {
    const float centerX = (x + kHalf) * static_cast<float>(surface.width);
    const float centerY = (y + kHalf) * static_cast<float>(surface.height);
    const float wholeX = static_cast<float>(static_cast<int>(centerX));
    const float wholeY = static_cast<float>(static_cast<int>(centerY));
    const int rawLeft = static_cast<int>(wholeX - 1.0f), rawRight = static_cast<int>(wholeX + 1.0f);
    const int rawTop = static_cast<int>(wholeY - 1.0f), rawBottom = static_cast<int>(wholeY + 1.0f);
    if (rawLeft >= surface.width || rawRight < 0 || rawTop >= surface.height || rawBottom < 0) return;

    const int left = std::max(rawLeft, 0), right = std::min(rawRight, surface.width - 1);
    const int top = std::max(rawTop, 0), bottom = std::min(rawBottom, surface.height - 1);
    for (int row = top; row <= bottom; ++row) {
        uint8_t* pixel = surface.bits + static_cast<ptrdiff_t>(row) * surface.pitchBytes + left * kBytesPerPixel;
        const float dy = static_cast<float>(row) - centerY;
        const float lowerY = (dy - kQuarter) * (dy - kQuarter);
        const float upperY = (dy + kQuarter) * (dy + kQuarter);
        for (int column = left; column <= right; ++column, pixel += kBytesPerPixel) {
            const float dx = static_cast<float>(column) - centerX;
            const float lowerX = (dx - kQuarter) * (dx - kQuarter);
            const float upperX = (dx + kQuarter) * (dx + kQuarter);
            const float lowerLeft = sample(lowerY + lowerX);
            const float lowerRight = sample(upperX + lowerY);
            const float middle = sample(dy * dy + dx * dx);
            const float upperLeft = sample(upperY + lowerX);
            const float upperRight = sample(upperY + upperX);
            float intensity = (upperLeft + upperRight) + (lowerRight + lowerLeft);
            intensity = intensity * kCornerWeight + middle * kCenterWeight;

            uint32_t value;
            std::memcpy(&value, pixel, sizeof value);
            const float red = channelToLinear(gamma, static_cast<int>((value >> kRedShift) & kChannelMask)) + intensity * color[0];
            const float green = channelToLinear(gamma, static_cast<int>((value >> kGreenShift) & kChannelMask)) + intensity * color[1];
            const float blue = channelToLinear(gamma, static_cast<int>(value & kChannelMask)) + intensity * color[2];
            const uint32_t packed = (static_cast<uint32_t>(linearToChannel(gamma, green)) & kChannelMask) << kGreenShift |
                                    (static_cast<uint32_t>(linearToChannel(gamma, red)) & kChannelMask) << kRedShift |
                                    (static_cast<uint32_t>(linearToChannel(gamma, blue)) & kChannelMask) | kOpaqueAlpha;
            std::memcpy(pixel, &packed, sizeof packed);
        }
    }
}

void renderGlints(const GlintSurface& surface, const GlintGamma& gamma, const GlintDot* dots, int count) {
    for (int row = 0; row < surface.height; ++row)
        std::memset(surface.bits + static_cast<ptrdiff_t>(row) * surface.pitchBytes, 0, static_cast<size_t>(surface.width) * kBytesPerPixel);
    for (int i = 0; i < count; ++i) drawGlint(surface, gamma, dots[i].x, dots[i].y, dots[i].color);
}

void buildGlintVertices(const GlintDot* dots, int count, int targetWidth, int targetHeight, GlintVertex* out) {
    const float width = static_cast<float>(targetWidth), height = static_cast<float>(targetHeight);
    const float inverseWidth = 1.0f / width, inverseHeight = 1.0f / height;
    // Clip space of a pixel column or row boundary; rows run downwards.
    const auto clipX = [&](int pixel) { return static_cast<float>(pixel * 2) * inverseWidth - kClipEdge; };
    const auto clipY = [&](int pixel) { return static_cast<float>(-pixel * 2) * inverseHeight + kClipEdge; };
    for (int i = 0; i < count; ++i) {
        const GlintDot& dot = dots[i];
        const float centerX = (dot.x + kHalf) * width;
        const float centerY = (dot.y + kHalf) * height;
        const float wholeX = static_cast<float>(flooredInt(centerX));
        const float wholeY = static_cast<float>(flooredInt(centerY));
        const int left = truncatedInt(wholeX - kQuadBefore), right = truncatedInt(wholeX + kQuadAfter);
        const int top = truncatedInt(wholeY - kQuadBefore), bottom = truncatedInt(wholeY + kQuadAfter);
        const float lowX = clipX(left), highX = clipX(right);
        const float lowY = clipY(top), highY = clipY(bottom);

        const float cornerX[kGlintVerticesPerQuad] = {static_cast<float>(left), static_cast<float>(right), static_cast<float>(right), static_cast<float>(left)};
        const float cornerY[kGlintVerticesPerQuad] = {static_cast<float>(top), static_cast<float>(top), static_cast<float>(bottom), static_cast<float>(bottom)};
        const float clip[kGlintVerticesPerQuad][2] = {{lowX, lowY}, {highX, lowY}, {highX, highY}, {lowX, highY}};
        for (int corner = 0; corner < kGlintVerticesPerQuad; ++corner) {
            GlintVertex& vertex = out[i * kGlintVerticesPerQuad + corner];
            vertex.position[0] = clip[corner][0];
            vertex.position[1] = clip[corner][1];
            vertex.position[2] = 0.0f;
            vertex.corner[0] = cornerX[corner];
            vertex.corner[1] = cornerY[corner];
            vertex.center[0] = centerX;
            vertex.center[1] = centerY;
            std::memcpy(vertex.color, dot.color, sizeof vertex.color);
        }
    }
}

EyeGlint::EyeGlint(TextureService& textures, float textureGamma) : textures_(textures) { buildGlintGamma(textureGamma, &gamma_); }

void EyeGlint::create() {
    if (renderTarget_) return;
    renderTarget_ = textures_.createRenderTarget(kRenderTargetName, kGlintTextureSize, kGlintTextureSize);
    if (renderTarget_) textures_.retain(renderTarget_);
    procedural_ = textures_.createProceduralTexture(kProceduralName, kModelTextureGroup, kGlintTextureSize, kGlintTextureSize, kGlintTextureFlags);
    if (procedural_) textures_.setRegenerator(procedural_, this);
    black_ = textures_.findTexture(kBlackTexture);
    if (black_) textures_.retain(black_);
}

void EyeGlint::destroy() {
    if (procedural_) {
        textures_.setRegenerator(procedural_, nullptr);
        textures_.release(procedural_);
        procedural_ = nullptr;
    }
    if (renderTarget_) {
        textures_.release(renderTarget_);
        renderTarget_ = nullptr;
    }
    if (black_) {
        textures_.release(black_);
        black_ = nullptr;
    }
}

EyeGlintDraw EyeGlint::prepare(const GlintJob& job, RenderFront& front, const GlintOptions& options) {
    if (black_ && !options.alwaysDraw) {
        // The comparison is stock's, so that a pixel width that is not a number takes the black texture.
        const float pixelWidth = front.pixelWidthOfSphere(&job.eye.origin.x, job.eyeRadius);
        if (!(pixelWidth >= options.pixelWidthThreshold)) return {black_};
    }
    job_ = job;
    if (!options.procedural && renderTarget_ && textures_.drawsGlintTarget()) return prepareTarget(job, front);
    return prepareImage(job, front);
}

EyeGlintDraw EyeGlint::prepareTarget(const GlintJob& job, RenderFront& front) {
    GlintDot dots[kMaxGlints];
    const int count = buildGlintList(job.eye, job.eyeRadius, job.view, job.lights, job.lightCount, dots, kMaxGlints);
    if (count == 0) return {black_};
    auto* vertices = static_cast<GlintVertex*>(front.allocFrameData(sizeof(GlintVertex) * kGlintVerticesPerQuad * static_cast<size_t>(count), alignof(GlintVertex)));
    buildGlintVertices(dots, count, textures_.width(renderTarget_), textures_.height(renderTarget_), vertices);
    return {renderTarget_, nullptr, vertices, static_cast<uint32_t>(count)};
}

EyeGlintDraw EyeGlint::prepareImage(const GlintJob& job, RenderFront& front) {
    if (!procedural_) return {black_};
    auto* image = static_cast<uint8_t*>(front.allocFrameData(kGlintImageBytes, alignof(uint32_t)));
    GlintDot dots[kMaxGlints];
    const int count = buildGlintList(job.eye, job.eyeRadius, job.view, job.lights, job.lightCount, dots, kMaxGlints);
    renderGlints({image, kGlintTextureSize, kGlintTextureSize, kGlintTextureSize * kBytesPerPixel}, gamma_, dots, count);
    return {procedural_, image};
}

void EyeGlint::fill(uint8_t* bits, int width, int height, int pitchBytes) {
    GlintDot dots[kMaxGlints];
    const int count = buildGlintList(job_.eye, job_.eyeRadius, job_.view, job_.lights, job_.lightCount, dots, kMaxGlints);
    renderGlints({bits, width, height, pitchBytes}, gamma_, dots, count);
}

}   // namespace sr
