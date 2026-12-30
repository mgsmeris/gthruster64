#include "gmod_texture.h"

#include <algorithm>
#include <cstdio>

namespace g64tex {
namespace {

constexpr int kFailedTextureSize = 32;   // stock's error texture, whatever our stand-in measures
constexpr uint32_t kAlphaFlags = VtfFlag::OneBitAlpha | VtfFlag::EightBitAlpha;

}   // namespace

TextureFront* TextureFront::of(TextureSystem& system, Texture* texture) {
    if (auto* existing = static_cast<TextureFront*>(texture->front())) return existing;
    auto* front = new TextureFront(system, texture);
    if (texture->adoptFront(front)) return front;
    delete front;   // another thread wrapped the texture first
    return static_cast<TextureFront*>(texture->front());
}

TextureFront::~TextureFront() {
    if (regenerator_) regenerator_->Release();
}

void TextureFront::textureDestroyed() { delete this; }

const TextureProps& TextureFront::props() const {
    texture_->waitForHeader();
    return texture_->props();
}

int TextureFront::GetMappingWidth() const { return failed() ? kFailedTextureSize : static_cast<int>(props().mappingWidth); }
int TextureFront::GetMappingHeight() const { return failed() ? kFailedTextureSize : static_cast<int>(props().mappingHeight); }
int TextureFront::GetActualWidth() const { return failed() ? kFailedTextureSize : static_cast<int>(props().actualWidth); }
int TextureFront::GetActualHeight() const { return failed() ? kFailedTextureSize : static_cast<int>(props().actualHeight); }
int TextureFront::GetMappingDepth() const { return failed() ? 1 : static_cast<int>(props().mappingDepth); }
int TextureFront::GetActualDepth() const { return failed() ? 1 : static_cast<int>(props().actualDepth); }
int TextureFront::GetNumAnimationFrames() const { return failed() ? 1 : static_cast<int>(props().frames); }
bool TextureFront::IsVolumeTexture() const { return !failed() && props().volume; }
bool TextureFront::IsCubeMap() const { return !failed() && props().cube; }
bool TextureFront::IsNormalMap() const { return !failed() && (props().flags & VtfFlag::Normal) != 0; }
unsigned int TextureFront::GetFlags() const { return failed() ? 0 : props().flags; }
ImageFormat TextureFront::GetImageFormat() const { return failed() ? ImageFormat::Bgra8888 : props().format; }

void TextureFront::reflectivity(float& r, float& g, float& b) const {
    constexpr float kFailedReflectivity = 0.5f;
    const float* value = props().reflectivity;
    r = failed() ? kFailedReflectivity : value[0];
    g = failed() ? kFailedReflectivity : value[1];
    b = failed() ? kFailedReflectivity : value[2];
}

// Stock: the flags word has one of the two alpha bits (0x3000).
bool TextureFront::IsTranslucent() const { return !failed() && (props().flags & kAlphaFlags) != 0; }

// Stock: bit 8 (NOMIP) of the flags word is clear.
bool TextureFront::IsMipmapped() const { return !failed() && (props().flags & VtfFlag::NoMip) == 0; }

void TextureFront::GetLowResColorSample(float s, float t, float* color) const {
    props();
    texture_->lowResColorSample(s, t, color);
}

void* TextureFront::GetResourceData(uint32_t type, size_t* bytes) const {
    props();
    return const_cast<uint8_t*>(texture_->resourceData(type & 0x00FFFFFF, bytes));
}

// Not read from the stock code: the bytes of the texture as it is held, with all frames and faces.
int TextureFront::GetApproximateVidMemBytes() const {
    return failed() ? 0 : static_cast<int>(std::min<uint64_t>(texture_->approximateBytes(), INT32_MAX));
}

void TextureFront::SetTextureRegenerator(gmod::ITextureRegenerator* regenerator) {
    if (regenerator_ && regenerator_ != regenerator) regenerator_->Release();
    regenerator_ = regenerator;
}

// Runs the regenerator over the kept pixels and uploads the result. A texture made from bits has no
// regenerator; Download() then restores the bits it was made from. A render target becomes opaque black, unless it is a depth buffer.
void TextureFront::Download(gmod::Rect* rect, int additionalCreationFlags) {
    if (regenerator_) {
        regenerate(rect, static_cast<uint32_t>(additionalCreationFlags));
    } else if (!texture_->retainedBits().empty()) {
        const TextureProps& p = props();
        const uint8_t* cursor = texture_->retainedBits().data();
        for (uint32_t mip = 0; mip < p.mips; mip++) {
            texture_->uploadImage(mip, 0, 0, p.format, cursor);
            cursor += ImageBytes(p.format, MipDimension(p.actualWidth, static_cast<int>(mip)), MipDimension(p.actualHeight, static_cast<int>(mip)), 1);
        }
        texture_->flushUploads();
    } else if (IsRenderTarget() && !rect && !IsDepthFormat(props().format) && texture_->renderTargetDesc().depth != RenderTargetDepth::Only) {
        system_.clearTarget(this);
    }
}

void TextureFront::regenerate(gmod::Rect* rect, uint32_t extraFlags) {
    const TextureProps& p = props();
    if (!scratchReady_) {
        if (!scratch_.Init(static_cast<int>(p.actualWidth), static_cast<int>(p.actualHeight), 1, p.format,
                           static_cast<int>(p.flags | extraFlags), 1, static_cast<int>(p.mips)))
            return;
        scratchReady_ = true;
    }
    gmod::Rect whole = {0, 0, static_cast<int>(p.actualWidth), static_cast<int>(p.actualHeight)};
    regenerator_->RegenerateTextureBits(this, &scratch_, rect ? rect : &whole);
    // Stock uploads the rectangle it asked the regenerator for and nothing else (ReconstructPartialTexture). Here that is done for
    // a texture without mips that has its whole image, which is what a page of characters is from its second character on: one
    // small rectangle goes up per character first drawn.
    if (rect && rect->x >= 0 && rect->y >= 0 && rect->width > 0 && rect->height > 0 && rect->width <= whole.width - rect->x &&
        rect->height <= whole.height - rect->y &&
        texture_->uploadRegion(p.format, scratch_.ImageData(0, 0, 0), static_cast<uint32_t>(rect->x), static_cast<uint32_t>(rect->y),
                               static_cast<uint32_t>(rect->width), static_cast<uint32_t>(rect->height))) {
        texture_->flushUploadsCollected();
        return;
    }
    for (int mip = 0; mip < scratch_.MipCount(); mip++) texture_->uploadImage(static_cast<uint32_t>(mip), 0, 0, p.format, scratch_.ImageData(0, 0, mip));
    texture_->flushUploads();
}

void TextureFront::SwapContents(gmod::ITexture* other) {
    TextureFront* front = from(other);
    if (!front) return;
    if (!texture_->swapContents(*front->texture_)) {
        if (const G64Core* core = system_.core()) core->Log("textures: SwapContents of %s with %s refused: streaming work in flight", GetName(), other->GetName());
        return;
    }
    std::swap(scratchReady_, front->scratchReady_);
    std::swap(regenerator_, front->regenerator_);
    std::swap(scratch_, front->scratch_);
}

// A readback of the GPU texture is a synchronisation point of the render design (S3); there is no caller on
// the paths a game session takes that we know of, so it reports failure.
bool TextureFront::SaveToFile(const char*) {
    if (const G64Core* core = system_.core()) core->Log("textures: ITexture::SaveToFile is not supported (%s)", GetName());
    return false;
}

// Not read from the stock code. A level-of-detail override changes how many mips the GPU texture holds, which
// needs a reload of the file; the reload path is not part of this phase, so the call is recorded and ignored.
void TextureFront::ForceLODOverride(int) {
    if (const G64Core* core = system_.core()) core->Log("textures: ITexture::ForceLODOverride is not supported (%s)", GetName());
}

}   // namespace g64tex
