#include "texture_system.h"

#include "pixel_convert.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <thread>

namespace g64tex {
namespace {

constexpr uint32_t kBlockSize = 4;
constexpr int kBoundGraceFrames = 3;        // a texture bound this recently is "wanted"
constexpr size_t kKeepBufferBytes = 16u << 20;   // a worker's read buffer larger than this is dropped after use
constexpr int kFileMipsFloorForBlocks = 4;
constexpr size_t kFreedPerJob = 16;            // retired contents one job frees: a worker is held for a few milliseconds at most
// How long the executor waits for a frame's collected copies. They are a few kilobytes, but the copy queue runs them after every
// copy submitted before them, up to a full ring of streamed mips. Past the limit the draws go on: a rectangle that is not on the
// GPU yet shows what the texture held before, for that frame.
constexpr std::chrono::milliseconds kCollectedWaitLimit{2};

std::vector<uint8_t>& readBuffer() {
    thread_local std::vector<uint8_t> buffer;
    return buffer;
}

}   // namespace

// ============================================================ Texture

Texture::Texture(TextureSystem& system, std::string name, std::string group, TextureKind kind)
    : system_(system), name_(std::move(name)), group_(std::move(group)), kind_(kind) {}

void Texture::waitForHeader() {
    if (headerReady()) return;
    if (const G64Core* core = system_.core()) core->Wait(&headerPending_, G64_FRAME);
    while (!headerReady()) std::this_thread::yield();
}

TextureView Texture::view(uint32_t frame) const {
    if (state() == TextureState::Failed) return system_.standIn(StandInKind::Error);
    const Residency* resident = residency_.load(std::memory_order_acquire);
    if (!resident) {
        if (!headerReady()) return TextureView{};
        StandInKind kind = StandInKind::Texture2D;
        if (props_.cube) kind = StandInKind::Cube;
        else if (props_.volume) kind = StandInKind::Volume;
        else if (props_.flags & VtfFlag::Normal) kind = StandInKind::Normal;
        TextureView standIn = system_.standIn(kind);
        return standIn;
    }
    TextureView result;
    result.gpu = frames_.empty() ? nullptr : frames_[frames_.size() > 1 ? frame % frames_.size() : 0].get();
    result.firstMip = resident->firstMip;
    result.version = resident->version;
    result.standIn = false;
    return result;
}

void Texture::publish(uint32_t firstMip) {
    const Residency* current = residency_.load(std::memory_order_relaxed);
    if (current && current->firstMip == firstMip) return;
    // A file's mips arrive from the smallest up, so a publication less detailed than what is resident is stale.
    if (current && kind_ == TextureKind::File && firstMip > current->firstMip) return;
    residencyHistory_.push_back({firstMip, current ? current->version + 1 : 1});
    residency_.store(&residencyHistory_.back(), std::memory_order_release);
    if (state() == TextureState::Failed) return;
    if (firstMip == 0) state_.store(TextureState::Full, std::memory_order_release);
    else state_.store(current ? TextureState::Partial : TextureState::LowMips, std::memory_order_release);
}

void Texture::lowResColorSample(float s, float t, float* color) const {
    if (lowRes_.empty()) {
        color[0] = 255.0f;
        color[1] = 255.0f;
        color[2] = 0.0f;
        return;
    }
    if (s < 0.0f) s += 1.0f - static_cast<float>(static_cast<int>(s));
    if (t < 0.0f) t += 1.0f - static_cast<float>(static_cast<int>(t));
    const float x = (s - static_cast<float>(static_cast<int>(s))) * static_cast<float>(lowResWidth_);
    const float y = (t - static_cast<float>(static_cast<int>(t))) * static_cast<float>(lowResHeight_);
    const int x0 = static_cast<int>(x), y0 = static_cast<int>(y);
    const int x1 = (x0 + 1) % static_cast<int>(lowResWidth_), y1 = (y0 + 1) % static_cast<int>(lowResHeight_);
    const float fx = x - static_cast<float>(x0), fy = y - static_cast<float>(y0);
    auto texel = [&](int px, int py, int channel) {
        return lowRes_[(static_cast<size_t>(py) * lowResWidth_ + static_cast<size_t>(px)) * 3 + channel] * (1.0f / 255.0f);
    };
    for (int c = 0; c < 3; c++) {
        const float top = texel(x0, y1, c) * (1 - fx) + texel(x1, y1, c) * fx;
        const float bottom = texel(x0, y0, c) * (1 - fx) + texel(x1, y0, c) * fx;
        color[c] = top * fy + bottom * (1 - fy);
    }
}

const uint8_t* Texture::resourceData(uint32_t tag, size_t* bytes) const {
    for (const Resource& resource : resources_) {
        if (resource.tag != tag) continue;
        if (bytes) *bytes = resource.bytes.size();
        return resource.bytes.data();
    }
    return nullptr;
}

uint64_t Texture::approximateBytes() const {
    uint64_t total = 0;
    for (uint32_t mip = 0; mip < props_.mips; mip++)
        total += ImageBytes(props_.format, MipDimension(props_.actualWidth, static_cast<int>(mip)),
                            MipDimension(props_.actualHeight, static_cast<int>(mip)), MipDimension(props_.actualDepth, static_cast<int>(mip)));
    return total * props_.frames * (props_.cube ? 6 : 1);
}

bool Texture::swapContents(Texture& other) {
    if (pendingJobs_.load() != 0 || other.pendingJobs_.load() != 0 || pendingPublications_.load() != 0 ||
        other.pendingPublications_.load() != 0)
        return false;
    std::swap(props_, other.props_);
    std::swap(info_, other.info_);
    frames_.swap(other.frames_);
    depth_.swap(other.depth_);
    lowRes_.swap(other.lowRes_);
    std::swap(lowResWidth_, other.lowResWidth_);
    std::swap(lowResHeight_, other.lowResHeight_);
    resources_.swap(other.resources_);
    retainedBits_.swap(other.retainedBits_);
    std::swap(renderTarget_, other.renderTarget_);
    source_.swap(other.source_);
    std::swap(kind_, other.kind_);
    std::swap(integerHdr_, other.integerHdr_);
    std::swap(mountGeneration_, other.mountGeneration_);
    std::swap(wholeUploaded_, other.wholeUploaded_);
    residencyHistory_.swap(other.residencyHistory_);
    const Residency* mine = residency_.load();
    const Residency* theirs = other.residency_.load();
    // The deques swapped their elements without moving them, so the pointers follow their elements.
    residency_.store(theirs);
    other.residency_.store(mine);
    const TextureState myState = state_.load();
    state_.store(other.state_.load());
    other.state_.store(myState);
    const bool myHeader = headerReady_.load();
    headerReady_.store(other.headerReady_.load());
    other.headerReady_.store(myHeader);
    return true;
}

bool Texture::uploadImage(uint32_t mip, uint32_t frame, uint32_t face, ImageFormat format, const uint8_t* bytes) {
    if (frame >= frames_.size() || mip >= props_.mips) return false;
    if (!system_.uploader().uploadImage(*frames_[frame], mip, face, format, bytes)) return false;
    if (mip == 0 && frame == 0 && face == 0) wholeUploaded_ = true;
    return true;
}

bool Texture::uploadRegion(ImageFormat format, const uint8_t* bytes, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    if (!wholeUploaded_ || props_.mips != 1 || frames_.size() != 1) return false;
    // `bytes` has the rows of the image as the texture's properties give it: the GPU texture must be that size.
    const GpuTextureDesc& desc = frames_[0]->desc();
    if (desc.width != props_.actualWidth || desc.height != props_.actualHeight) return false;
    return system_.uploader().uploadRegion(*frames_[0], 0, 0, format, bytes, x, y, width, height);
}

void Texture::flushUploads() {
    system_.addPublication(*this, 0, system_.uploader().flush());
}

void Texture::flushUploadsCollected() {
    if (!system_.collectsSubmissions_) {
        flushUploads();
        return;
    }
    std::lock_guard<std::mutex> lock(system_.publicationMutex_);
    if (submissionCollected_) return;
    submissionCollected_ = true;
    // Counted from now on, as a submitted upload is: the texture is neither freed nor swapped while its copies wait.
    pendingPublications_.fetch_add(1);
    system_.collected_.push_back(this);
    system_.hasCollected_.store(true, std::memory_order_release);
}

// ============================================================ names

std::string TextureSystem::normalizeName(std::string_view name) {
    std::string result(name);
    for (char& c : result) c = c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    // As stock (0x41120): any extension goes, a script's "my.target" too, but for the ".hdr" of a cubemap.
    constexpr std::string_view kHdr = ".hdr";
    if (result.size() > kHdr.size() && result.ends_with(kHdr)) return result;
    const size_t end = result.find_last_of("./");
    if (end != std::string::npos && end > 0 && result[end] == '.') result.resize(end);
    return result;
}

void TextureSystem::log(const char* format, ...) const {
    if (!config_.core) return;
    va_list args;
    va_start(args, format);
    config_.core->LogV(format, args);
    va_end(args);
}

// ============================================================ loading a file texture

Texture* TextureSystem::loadFile(std::string_view name, std::string_view group) {
    const std::string key = normalizeName(name);
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto found = byName_.find(key); found != byName_.end()) {
        Texture* existing = found->second;
        // Stock destroys a texture nobody holds when it unloads materials, and reads the file at the next use: a removed texture is
        // not taken back. Nor is one that was only read ahead, before files were mounted: the game never had it, and stock would
        // read the file now. One the game was given stays as it is until it is removed, failed or not, as in stock.
        const bool outdated = existing->kind_ == TextureKind::File && existing->refCount() == 0 && !existing->front() &&
                              existing->mountGeneration_ != mountGeneration_.load(std::memory_order_relaxed);
        if (!existing->dead_.load() && !outdated) {
            existing->addRef();
            return existing;
        }
        // An outdated one was read ahead and nobody can have it.
        if (outdated) markDead(*existing);
        byName_.erase(found);
    }
    auto texture = std::unique_ptr<Texture>(new Texture(*this, key, std::string(group), TextureKind::File));
    Texture* raw = texture.get();
    raw->addRef();
    textures_.push_back(std::move(texture));
    byName_.emplace(key, raw);
    startChain(*raw);
    return raw;
}

// Whichever comes last, the use or the header, tells them.
void TextureSystem::tellMessages(Texture& texture, MessagesDue now) {
    if (texture.toldMessages_.load(std::memory_order_relaxed) & now) return;
    const uint8_t before = texture.toldMessages_.fetch_or(now, std::memory_order_acq_rel);
    if ((before & now) || (before | now) != (Used | HeaderRead) || !config_.warn) return;
    for (const char* message : texture.info_.messages) config_.warn("%s", message);
}

Texture* TextureSystem::findLoaded(std::string_view name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = byName_.find(normalizeName(name));
    return found == byName_.end() || found->second->dead_.load() ? nullptr : found->second;
}

Texture* TextureSystem::holdLoaded(std::string_view name) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = byName_.find(normalizeName(name));
    if (found == byName_.end() || found->second->dead_.load()) return nullptr;
    found->second->addRef();
    return found->second;
}

void TextureSystem::startChain(Texture& texture) {
    texture.integerHdr_ = integerHdrNow();
    texture.mountGeneration_ = mountGeneration_.load(std::memory_order_relaxed);
    activeChains_.fetch_add(1);
    texture.pendingJobs_.fetch_add(1);
    texture.job_ = {this, &texture, StepHeader, 0};
    config_.core->Submit(&TextureSystem::runJob, &texture.job_, G64_FRAME, &texture.headerPending_);
}

void TextureSystem::submitStep(Texture& texture, Step step, int mip) {
    texture.pendingJobs_.fetch_add(1);
    texture.job_ = {this, &texture, step, mip};
    config_.core->Submit(&TextureSystem::runJob, &texture.job_, step == StepTail ? G64_LOAD : priorityFor(texture), nullptr);
}

G64Priority TextureSystem::priorityFor(const Texture& texture) const {
    const uint64_t bound = texture.lastBoundFrame_.load(std::memory_order_relaxed);
    const bool wanted = bound != 0 && frame_.load(std::memory_order_relaxed) - bound <= kBoundGraceFrames;
    return wanted || loading_.load(std::memory_order_relaxed) ? G64_LOAD : G64_STREAM;
}

void TextureSystem::runJob(void* context) {
    const Texture::Job job = *static_cast<Texture::Job*>(context);
    job.system->runStep(*job.texture, static_cast<Step>(job.step), job.mip);
}

void TextureSystem::runStep(Texture& texture, Step step, int mip) {
    if (texture.dead_.load() && step != StepHeader) {
        finishChain(texture);
    } else if (texture.state() == TextureState::Failed) {
        // an earlier step failed and already ended the chain
    } else {
        switch (step) {
            case StepHeader: stepHeader(texture); break;
            case StepTail: stepTail(texture); break;
            case StepMip: stepMip(texture, mip); break;
        }
    }
    texture.pendingJobs_.fetch_sub(1, std::memory_order_release);
}

void TextureSystem::failTexture(Texture& texture, const char* reason) {
    if (texture.name_.rfind("_rt_", 0) == 0)
        log("textures: %s asked for before the render target is made; it becomes the target when the game makes it", texture.name_.c_str());
    else
        log("textures: %s failed: %s", texture.name_.c_str(), reason);
    texture.state_.store(TextureState::Failed, std::memory_order_release);
    texture.headerReady_.store(true, std::memory_order_release);
    texture.source_.reset();
    failed_.fetch_add(1);
    activeChains_.fetch_sub(1);
}

void TextureSystem::finishChain(Texture& texture) {
    texture.source_.reset();
    activeChains_.fetch_sub(1);
}

// Stock 0x3C370. The LOD resource gives the log2 of the largest size at picmip 0; it counts for a texture without LOD (NoLod) too, which
// only a picmip above 0 leaves alone. A picmip below 0 gives back what the resource takes.
uint32_t TextureSystem::chooseBaseMip(const VtfInfo& info) const {
    if (info.mips <= 1) return 0;
    constexpr uint32_t kSmallest = 4, kMaxShift = 30;
    uint32_t limitX = info.width, limitY = info.height;
    if (info.lodClampX != 0 && info.lodClampY != 0) {
        limitX = std::min(limitX, 1u << std::min<uint32_t>(info.lodClampX, kMaxShift));
        limitY = std::min(limitY, 1u << std::min<uint32_t>(info.lodClampY, kMaxShift));
    }
    const int picmip = picmip_.load();
    if (!(info.flags & VtfFlag::NoLod))
        for (int step = 0; step < picmip && limitX > kSmallest && limitY > kSmallest; ++step) limitX >>= 1, limitY >>= 1;
    for (int step = 0; step < -picmip && limitX < info.width && limitY < info.height; ++step) limitX <<= 1, limitY <<= 1;
    uint32_t skip = 0;
    while (skip + 1 < info.mips && (info.width >> skip > limitX || info.height >> skip > limitY)) skip++;
    if (IsBlockCompressed(info.format))
        while (skip > 0 && std::min(MipDimension(info.width, static_cast<int>(skip)), MipDimension(info.height, static_cast<int>(skip))) < kFileMipsFloorForBlocks)
            skip--;
    return skip;
}

bool TextureSystem::createFileResources(Texture& texture) {
    VtfInfo& info = texture.info_;
    GpuFormat plan;
    if (!PlanGpuFormat(info.format, plan)) return false;
    const uint32_t base = chooseBaseMip(info);
    const int kept = GameMipCount(MipDimension(info.width, static_cast<int>(base)), MipDimension(info.height, static_cast<int>(base)),
                                  MipDimension(info.depth, static_cast<int>(base)), info.flags);
    info.mips = std::min(info.mips, base + static_cast<uint32_t>(kept));   // the smaller ones of the file are not read
    GpuTextureDesc desc;
    desc.width = MipDimension(info.width, static_cast<int>(base));
    desc.height = MipDimension(info.height, static_cast<int>(base));
    desc.depth = MipDimension(info.depth, static_cast<int>(base));
    desc.mips = info.mips - base;
    desc.cube = info.isCubeMap();
    desc.format = plan;

    TextureProps& props = texture.props_;
    props.mappingWidth = info.width;
    props.mappingHeight = info.height;
    props.mappingDepth = info.depth;
    props.actualWidth = desc.width;
    props.actualHeight = desc.height;
    props.actualDepth = desc.depth;
    props.frames = info.frames;
    props.mips = desc.mips;
    props.baseMip = base;
    props.flags = info.flags;
    props.format = info.format;
    props.cube = desc.cube;
    props.volume = info.depth > 1;
    std::copy(std::begin(info.reflectivity), std::end(info.reflectivity), props.reflectivity);
    props.bumpScale = info.bumpScale;

    for (uint32_t frame = 0; frame < info.frames; frame++) {
        std::unique_ptr<GpuTexture> gpu = GpuTexture::create(config_.device, desc);
        if (!gpu) return false;
        texture.frames_.push_back(std::move(gpu));
    }
    return true;
}

void TextureSystem::stepHeader(Texture& texture) {
    const std::string path = "materials/" + texture.name_ + ".vtf";
    texture.source_ = config_.files->open(path);
    // A cubemap without an HDR file shows its other one, under the HDR name (stock 0x3EDD1).
    constexpr std::string_view kHdr = ".hdr";
    if (!texture.source_ && texture.name_.ends_with(kHdr))
        texture.source_ = config_.files->open("materials/" + texture.name_.substr(0, texture.name_.size() - kHdr.size()) + ".vtf");
    if (!texture.source_) return failTexture(texture, "file not found");
    if (const VtfError error = ReadVtfInfo(*texture.source_, texture.info_); error != VtfError::None)
        return failTexture(texture, VtfErrorName(error));
    const VtfInfo& info = texture.info_;

    if (info.lowResBytes != 0) {
        std::vector<uint8_t> thumbnail;
        std::vector<float> decoded(size_t{info.lowResWidth} * info.lowResHeight * 4);
        if (ReadVtfLowRes(*texture.source_, info, thumbnail) == VtfError::None &&
            DecodeToRgbaF(info.lowResFormat, thumbnail.data(), info.lowResWidth, info.lowResHeight, 1, decoded.data())) {
            texture.lowResWidth_ = info.lowResWidth;
            texture.lowResHeight_ = info.lowResHeight;
            texture.lowRes_.resize(decoded.size() / 4 * 3);
            for (size_t i = 0; i < decoded.size() / 4; i++)
                for (int c = 0; c < 3; c++)
                    texture.lowRes_[i * 3 + c] = static_cast<uint8_t>(std::lround(std::clamp(decoded[i * 4 + c], 0.0f, 1.0f) * 255.0f));
        }
    }
    for (int i = 0; i < info.resourceCount; i++) {
        const uint32_t tag = info.resources[i].tag;
        if (tag == VtfResourceTag::LowRes || tag == VtfResourceTag::Image) continue;
        Texture::Resource resource{tag, {}};
        if (ReadVtfResource(*texture.source_, info, tag, resource.bytes) == VtfError::None) texture.resources_.push_back(std::move(resource));
    }
    if (!createFileResources(texture)) return failTexture(texture, "unsupported format or out of GPU memory");

    texture.state_.store(TextureState::HeaderRead, std::memory_order_release);
    texture.headerReady_.store(true, std::memory_order_release);
    if (!info.messages.empty()) tellMessages(texture, HeaderRead);
    if (staleHdr(texture)) hdrStale_.store(true, std::memory_order_release);   // the type changed before this header could be looked at
    loaded_.fetch_add(1);
    submitStep(texture, StepTail, 0);
}

void TextureSystem::addPublication(Texture& texture, uint32_t firstMip, uint64_t fence) {
    texture.pendingPublications_.fetch_add(1);
    std::lock_guard<std::mutex> lock(publicationMutex_);
    publications_.push_back({&texture, firstMip, fence});
}

// Reads file mips firstMip..lastMip in one range, uploads every frame and face of them, and queues
// the publication of the new residency.
bool TextureSystem::uploadMips(Texture& texture, int firstMip, int lastMip) {
    const VtfInfo& info = texture.info_;
    const int base = static_cast<int>(texture.props_.baseMip);
    std::vector<uint8_t>& data = readBuffer();
    if (const VtfError error = ReadVtfMips(*texture.source_, info, firstMip, lastMip, data); error != VtfError::None) {
        failTexture(texture, VtfErrorName(error));
        return false;
    }
    if (texture.integerHdr_ && info.format == ImageFormat::Rgba16161616F) ScaleHalvesToIntegerHdr(data.data(), data.size());
    const uint64_t spanStart = VtfMipSpan(info, firstMip, lastMip).offset;
    uint64_t uploaded = 0;
    for (int mip = lastMip; mip >= firstMip; mip--) {
        for (uint32_t frame = 0; frame < info.frames; frame++) {
            for (uint32_t face = 0; face < info.gpuFaces(); face++) {
                const uint8_t* source = data.data() + (VtfFaceOffset(info, mip, frame, face) - spanStart);
                if (!uploader().uploadImage(*texture.frames_[frame], static_cast<uint32_t>(mip - base), face, info.format, source)) {
                    failTexture(texture, "upload failed");
                    return false;
                }
            }
        }
        uploaded += info.mipBlockBytes[mip] * info.frames * info.faces;
    }
    mipsUploaded_.fetch_add(static_cast<uint64_t>(lastMip - firstMip + 1));
    bytesUploaded_.fetch_add(uploaded);
    addPublication(texture, static_cast<uint32_t>(firstMip - base), uploader().flush());
    if (data.capacity() > kKeepBufferBytes) std::vector<uint8_t>().swap(data);
    return true;
}

void TextureSystem::stepTail(Texture& texture) {
    const VtfInfo& info = texture.info_;
    const int base = static_cast<int>(texture.props_.baseMip);
    const int last = static_cast<int>(info.mips) - 1;
    int tailFirst = last;
    while (tailFirst > base && std::max(MipDimension(info.width, tailFirst - 1), MipDimension(info.height, tailFirst - 1)) <= config_.tailMaxDimension)
        tailFirst--;
    if (!uploadMips(texture, tailFirst, last)) return;
    if (tailFirst > base) submitStep(texture, StepMip, tailFirst - 1);
    else finishChain(texture);
}

void TextureSystem::stepMip(Texture& texture, int mip) {
    const VtfInfo& info = texture.info_;
    const uint64_t bytes = info.mipBlockBytes[mip] * info.frames * info.faces;
    const uint64_t before = frameBytes_.fetch_add(bytes, std::memory_order_relaxed);
    if (before != 0 && before >= config_.frameUploadBudget && !loading_.load(std::memory_order_relaxed)) {
        frameBytes_.fetch_sub(bytes, std::memory_order_relaxed);
        deferredCount_.fetch_add(1);
        // The deferred step counts as a pending job until it runs again, so sweep() cannot free the texture while
        // deferred_ still points at it (it may be released and marked dead meanwhile).
        texture.pendingJobs_.fetch_add(1);
        std::lock_guard<std::mutex> lock(deferredMutex_);
        deferred_.push_back({&texture, mip});
        return;
    }
    if (!uploadMips(texture, mip, mip)) return;
    if (mip > static_cast<int>(texture.props_.baseMip)) submitStep(texture, StepMip, mip - 1);
    else finishChain(texture);
}

// ============================================================ frame work

// The frame number only moves forward: bound marks and the grace checks compare against it.
void TextureSystem::beginFrame(uint64_t frame) {
    if (frame > frame_.load(std::memory_order_relaxed)) frame_.store(frame, std::memory_order_relaxed);
    if (const bool integerHdr = integerHdrNow(); hdrStale_.exchange(false, std::memory_order_acq_rel) || integerHdr != frameIntegerHdr_) {
        frameIntegerHdr_ = integerHdr;
        rereadStale(integerHdr ? "integer HDR on" : "integer HDR off");
    }
    resumeDeferred();
    pump();
}

// Starts a new upload budget and resubmits the mips it deferred.
void TextureSystem::resumeDeferred() {
    frameBytes_.store(0, std::memory_order_relaxed);
    std::vector<Deferred> resume;
    {
        std::lock_guard<std::mutex> lock(deferredMutex_);
        resume.swap(deferred_);
    }
    // The budget lets a few of them through; the rest are deferred again by their own job.
    // Each carries the pending job count stepMip took when it deferred it; the job's runStep gives it back.
    for (const Deferred& item : resume) {
        item.texture->job_ = {this, item.texture, StepMip, item.mip};
        config_.core->Submit(&TextureSystem::runJob, &item.texture->job_, priorityFor(*item.texture), nullptr);
    }
}

void TextureSystem::pump() {
    {
        std::lock_guard<std::mutex> lock(publicationMutex_);
        for (size_t i = 0; i < publications_.size();) {
            if (!uploader().isComplete(publications_[i].fence)) {
                i++;
                continue;
            }
            publications_[i].texture->publish(publications_[i].firstMip);
            publications_[i].texture->pendingPublications_.fetch_sub(1);
            publications_.erase(publications_.begin() + static_cast<ptrdiff_t>(i));   // in order: a texture's earlier publication goes first
        }
    }
    sweep();
    if (!retired_.empty()) freeRetired();
}

bool TextureSystem::submitCollected() {
    const bool unawaited = collectedUnawaited_.load(std::memory_order_relaxed) && collectedUnawaited_.exchange(false, std::memory_order_acq_rel);
    if (!hasCollected_.load(std::memory_order_acquire)) return unawaited;
    std::lock_guard<std::mutex> lock(publicationMutex_);
    hasCollected_.store(false, std::memory_order_release);
    if (collected_.empty()) return unawaited;
    const uint64_t fence = uploader().flush();
    for (Texture* texture : collected_) {
        texture->submissionCollected_ = false;
        publications_.push_back({texture, 0, fence});
    }
    collected_.clear();
    collectedFence_.store(fence, std::memory_order_release);   // under the mutex: the values only grow
    return true;
}

void TextureSystem::awaitCollected() { uploader().waitFor(collectedFence_.load(std::memory_order_acquire), kCollectedWaitLimit); }

void TextureSystem::finishUploads(Texture& texture) {
    if (texture.pendingPublications_.load() == 0) return;
    // The wait below is for this texture's copies only: the renderer still has to hear of the others' (submitCollected).
    if (submitCollected()) collectedUnawaited_.store(true, std::memory_order_release);
    uint64_t last = 0;
    const auto isIts = [&](const auto& publication) { return publication.texture == &texture; };
    {
        std::lock_guard<std::mutex> lock(publicationMutex_);
        for (const auto& publication : publications_)
            if (isIts(publication)) last = std::max(last, publication.fence);
    }
    uploader().waitFor(last);
    std::lock_guard<std::mutex> lock(publicationMutex_);
    std::erase_if(publications_, [&](const auto& publication) {
        if (!isIts(publication) || publication.fence > last) return false;
        texture.publish(publication.firstMip);
        texture.pendingPublications_.fetch_sub(1);
        return true;
    });
}

void TextureSystem::sweep() {
    // Nearly every frame has nothing to remove, and the list is thousands of textures long.
    if (deadCount_.load(std::memory_order_relaxed) == 0) return;
    const uint64_t now = frame_.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t i = 0; i < textures_.size();) {
        Texture& texture = *textures_[i];
        if (!texture.dead_.load()) {
            i++;
            continue;
        }
        const bool idle = texture.pendingJobs_.load() == 0 && texture.pendingPublications_.load() == 0;
        // A reference taken through a pointer somebody kept without one, where stock's texture would be gone under its holder: the
        // texture stays for those who have the pointer. Its jobs have ended by then (a removed texture's chain is cut), so what
        // they left unread of the file is read again, unless a replacement that is on its way brings the whole file anyway.
        if (texture.refCount() > 0) {
            if (idle) {
                texture.dead_.store(false);
                deadCount_.fetch_sub(1, std::memory_order_relaxed);
                const TextureState state = texture.state();
                const bool replaced = std::any_of(replacements_.begin(), replacements_.end(), [&](const Replacement& replacement) { return replacement.target == &texture; });
                if (texture.kind_ == TextureKind::File && state != TextureState::Full && state != TextureState::Failed && !replaced) startReplacement(texture);
            }
            i++;
            continue;
        }
        if (texture.hasBinding()) {
            handlesToRelease_.store(true, std::memory_order_release);
            i++;
            continue;
        }
        const uint64_t bound = texture.lastBoundFrame_.load(std::memory_order_relaxed);
        // Draws recorded up to kBoundGraceFrames ago may still be executing on the GPU.
        const bool unused = now >= texture.deadFrame_.load(std::memory_order_relaxed) + kBoundGraceFrames && (bound == 0 || now >= bound + kBoundGraceFrames);
        if (!idle || !unused) {
            i++;
            continue;
        }
        if (Texture::Front* front = texture.front()) front->textureDestroyed();
        for (size_t r = 0; r < replacements_.size(); r++) {
            if (replacements_[r].target != &texture) continue;
            retired_.push_back({std::move(replacements_[r].contents), now});
            replacements_.erase(replacements_.begin() + static_cast<ptrdiff_t>(r));
            break;
        }
        deadCount_.fetch_sub(1, std::memory_order_relaxed);
        // The name may be another texture's by now: one read anew, or made under the same name.
        if (const auto named = byName_.find(texture.name_); named != byName_.end() && named->second == &texture) byName_.erase(named);
        // Unused for long enough already: freeRetired frees it at its pace, so that the textures of a whole map do not go in one frame.
        retired_.push_back({std::move(textures_[i]), now - kBoundGraceFrames});
        textures_[i] = std::move(textures_.back());
        textures_.pop_back();
    }
}

void TextureSystem::release(Texture* texture) {
    if (texture->release() > 0) return;
    if (texture->headerReady() && (texture->props_.flags & VtfFlag::ImmediateCleanup)) markDead(*texture);
}

void TextureSystem::removeIfUnreferenced(Texture* texture) {
    if (texture->refCount() == 0) markDead(*texture);
}

void TextureSystem::markDead(Texture& texture) {
    if (texture.dead_.load()) return;
    texture.deadFrame_.store(frame_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    if (texture.dead_.exchange(true)) return;
    deadCount_.fetch_add(1, std::memory_order_relaxed);
    if (texture.hasBinding()) handlesToRelease_.store(true, std::memory_order_release);
}

void TextureSystem::removeUnused() {
    size_t removed = 0, kept = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const std::unique_ptr<Texture>& texture : textures_) {
            if (texture->dead_.load()) continue;
            if (texture->refCount() > 0) {
                ++kept;
                continue;
            }
            markDead(*texture);
            ++removed;
        }
    }
    if (removed != 0) log("textures: %zu textures nobody holds are removed, %zu stay", removed, kept);
}

// ============================================================ a new picmip or HDR type

void TextureSystem::setPicmip(int picmip) {
    if (picmip_.exchange(picmip, std::memory_order_relaxed) == picmip) return;
    rereadStale("a new picmip");
}

bool TextureSystem::staleHdr(const Texture& texture) const {
    return texture.info_.format == ImageFormat::Rgba16161616F && texture.integerHdr_ != integerHdrNow();
}

void TextureSystem::rereadStale(const char* reason) {
    std::vector<Texture*> stale;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const std::unique_ptr<Texture>& texture : textures_) {
            if (texture->kind_ != TextureKind::File || !texture->headerReady() || texture->dead_.load()) continue;
            if (texture->state() == TextureState::Failed) continue;
            if (staleHdr(*texture) || chooseBaseMip(texture->info_) != texture->props_.baseMip) stale.push_back(texture.get());
        }
    }
    // A replacement read for an earlier picmip or HDR type is overtaken: it may still be streaming, so it waits among the retired.
    const uint64_t now = frame_.load(std::memory_order_relaxed);
    for (Replacement& replacement : replacements_) retired_.push_back({std::move(replacement.contents), now});
    replacements_.clear();
    for (Texture* target : stale) startReplacement(*target);
    if (!stale.empty()) log("textures: %s (picmip %d), %zu loaded textures are read again", reason, picmip_.load(std::memory_order_relaxed), stale.size());
}

void TextureSystem::startReplacement(Texture& target) {
    auto contents = std::unique_ptr<Texture>(new Texture(*this, target.name_, target.group_, TextureKind::File));
    contents->lastBoundFrame_.store(target.lastBoundFrame_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    startChain(*contents);
    replacements_.push_back({&target, std::move(contents)});
}

size_t TextureSystem::reread(const std::function<bool(const Texture&)>& wanted) {
    std::vector<Texture*> picked;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const std::unique_ptr<Texture>& texture : textures_) {
            // One whose header is not read yet reads the file as it is now anyway.
            if (texture->kind_ != TextureKind::File || !texture->headerReady() || texture->dead_.load()) continue;
            if (wanted(*texture)) picked.push_back(texture.get());
        }
    }
    const uint64_t now = frame_.load(std::memory_order_relaxed);
    for (Texture* target : picked) {
        // A replacement the texture still waits for is overtaken; those of other textures go on.
        const auto earlier = std::find_if(replacements_.begin(), replacements_.end(), [&](const Replacement& replacement) { return replacement.target == target; });
        if (earlier != replacements_.end()) {
            retired_.push_back({std::move(earlier->contents), now});
            replacements_.erase(earlier);
        }
        startReplacement(*target);
    }
    if (!picked.empty()) log("textures: %zu loaded textures are read again from their files", picked.size());
    return picked.size();
}

// Every replacement is read, and at least one target can take its own now: applyReplacements (which waits for the render
// thread) is not asked for while every target that is left still streams.
bool TextureSystem::replacementsReady() const {
    if (replacements_.empty()) return false;
    bool anyTargetIdle = false;
    for (const Replacement& replacement : replacements_) {
        const Texture& contents = *replacement.contents;
        if (contents.pendingJobs_.load() != 0 || contents.pendingPublications_.load() != 0) return false;
        // The header job ends the chain of a failed file; any other chain ends with the base mip published.
        if (contents.state() != TextureState::Failed && contents.state() != TextureState::Full) return false;
        const Texture& target = *replacement.target;
        anyTargetIdle = anyTargetIdle || target.dead_.load() || (target.pendingJobs_.load() == 0 && target.pendingPublications_.load() == 0);
    }
    return anyTargetIdle;
}

void TextureSystem::applyReplacements() {
    const uint64_t now = frame_.load(std::memory_order_relaxed);
    std::vector<Replacement> waiting;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (Replacement& replacement : replacements_) {
            Texture& target = *replacement.target;
            // A texture still streaming its own mips takes its replacement at a later call; a removed one never does.
            const bool targetBusy = target.pendingJobs_.load() != 0 || target.pendingPublications_.load() != 0;
            if (targetBusy && !target.dead_.load()) {
                waiting.push_back(std::move(replacement));
                continue;
            }
            // A stream job of the target that started since the check refuses the swap: it is tried again at a later call.
            if (!target.dead_.load() && replacement.contents->state() == TextureState::Full && !target.swapContents(*replacement.contents)) {
                waiting.push_back(std::move(replacement));
                continue;
            }
            retired_.push_back({std::move(replacement.contents), now});
        }
    }
    replacements_ = std::move(waiting);
}

// Releasing a GPU resource costs a fraction of a millisecond in the driver, and a load or a new picmip retires thousands of textures
// at once: a worker does it, one job at a time.
void TextureSystem::freeRetired() {
    if (freeJob_.pending != 0) return;
    const uint64_t now = frame_.load(std::memory_order_relaxed);
    for (size_t i = 0; i < retired_.size() && freeing_.size() < kFreedPerJob;) {
        const Texture& contents = *retired_[i].contents;
        const bool idle = contents.pendingJobs_.load() == 0 && contents.pendingPublications_.load() == 0;
        // Draws recorded up to kBoundGraceFrames ago may still be executing on the GPU with the old contents.
        if (!idle || now < retired_[i].frame + kBoundGraceFrames) {
            i++;
            continue;
        }
        freeing_.push_back(std::move(retired_[i].contents));
        if (i + 1 < retired_.size()) retired_[i] = std::move(retired_.back());
        retired_.pop_back();
    }
    if (freeing_.empty()) return;
    config_.core->Submit([](void* system) { static_cast<TextureSystem*>(system)->freeing_.clear(); }, this, G64_STREAM, &freeJob_);
}

bool TextureSystem::waitForIdle(uint32_t timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    // Pumps without starting a frame: the frame number belongs to the game's frames, and the bound marks compare against it.
    for (;;) {
        resumeDeferred();
        submitCollected();
        pump();
        bool publicationsDone;
        {
            std::lock_guard<std::mutex> lock(publicationMutex_);
            publicationsDone = publications_.empty();
        }
        if (activeChains_.load() == 0 && publicationsDone) return true;
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

TextureStats TextureSystem::stats() const {
    TextureStats result;
    result.texturesLoaded = loaded_.load();
    result.texturesFailed = failed_.load();
    result.mipsUploaded = mipsUploaded_.load();
    result.bytesUploaded = bytesUploaded_.load();
    result.jobsDeferred = deferredCount_.load();
    result.chainsActive = activeChains_.load();
    return result;
}

TextureSystem::~TextureSystem() {
    waitForIdle(30000);
    config_.core->Wait(&freeJob_, G64_STREAM);
    config_.uploader->waitIdle();
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& texture : textures_)
        if (Texture::Front* front = texture->front()) front->textureDestroyed();
}

}   // namespace g64tex
