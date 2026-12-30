// Meshes built by the studio renderer's workers (G64StudioRender001), and what does not wait for them:
//  - the collision set the engine asks for in the middle of a packet, while no mesh of the models in flight ever finishes;
//  - the getters, which leave the builds to MarkFrame however often they are called;
//  - animation blocks, while finishing meshes takes more than a frame has for it;
//  - one mesh asked for by its header (util.GetModelMeshes), which is finished alone;
//  - a renderer that refuses a build, whose model goes through LoadModel;
//  - a mesh something asks for in play, which is finished before the ones that have waited longer;
//  - a map load, where the getter reads and finishes the mesh it is asked for as LoadModel would, however far its files have come,
//    whoever said the load began, and no longer than to the first EndMapLoad or to a mesh that is not built within a minute.

namespace builds {

using g64dc::ext::DcStats;

DcStats statsOf(OurImage& ours) {
    DcStats stats;
    ours.extension->GetStats(&stats);
    return stats;
}

void* getHardware(OurImage& ours, MdlHandle h) { return conform::vcall<void*>(ours.mdl(), mdl::GetHardwareData, h); }
void* getHeader(OurImage& ours, MdlHandle h) { return conform::vcall<void*>(ours.mdl(), mdl::GetStudioHdr, h); }
bool loadingMesh(OurImage& ours, MdlHandle h) { return ours.extension->IsLoading(h, static_cast<int>(DataType::StudioHwData)); }

std::vector<MdlHandle> touch(OurImage& ours, const std::vector<std::string>& names) {
    std::vector<MdlHandle> handles;
    for (const std::string& name : names) {
        handles.push_back(conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, name.c_str()));
        conform::vcall<void>(ours.mdl(), mdl::TouchAllData, handles.back());
    }
    return handles;
}

// Marks frames until a build of each model in `handles` that will have one has started.
void startBuilds(OurImage& ours, const FakeStudioExt& renderer, int expected) {
    for (int i = 0; i < 2000 && renderer.prepared + renderer.refused < expected; ++i) {
        conform::vcall<void>(ours.mdl(), mdl::MarkFrame);
        Sleep(5);
    }
}

int countPublished(OurImage& ours, const std::vector<MdlHandle>& handles) {
    int published = 0;
    for (MdlHandle h : handles) published += conform::vcall<bool>(ours.mdl(), mdl::IsDataLoaded, h, static_cast<int>(DataType::StudioHwData)) ? 1 : 0;
    return published;
}

void test(const Options& options, StockSetup& stock, const std::vector<std::string>& all, int& counter) {
    section("our datacache.dll: meshes on the workers, and what does not wait for them");
    const std::vector<std::string> names(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(std::min<size_t>(all.size(), 40)));

    // What the same models answer when LoadModel builds their meshes.
    std::vector<bool> hasMesh, hasCollision;
    int meshes = 0, collisions = 0;
    {
        stock.world.setExtensions(nullptr, nullptr);
        OurImage plain;
        if (!bringUp(options, counter, plain, "")) { expect(false, "our DLL did not come up"); return; }
        const std::vector<MdlHandle> handles = touch(plain, names);
        settleAll(plain, 1);
        for (MdlHandle h : handles) {
            hasMesh.push_back(getHardware(plain, h) != nullptr);
            hasCollision.push_back(conform::vcall<void*>(plain.mdl(), mdl::GetVCollide, h) != nullptr);
            meshes += hasMesh.back();
            collisions += hasCollision.back();
        }
        plain.image.shutdownAndDisconnect();
    }
    expect(meshes > 1 && collisions > 1, "the models have meshes and collision sets (%d, %d of %zu)", meshes, collisions, names.size());

    {
        FakeStudioExt renderer;
        renderer.neverFinish = true;
        stock.world.setExtensions(&renderer, nullptr);
        OurImage ours;
        if (!bringUp(options, counter, ours, "")) { expect(false, "our DLL did not come up with the extension"); return; }
        std::vector<MdlHandle> handles;
        for (const std::string& name : names) {
            handles.push_back(conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, name.c_str()));
            getHardware(ours, handles.back());   // the mesh alone: the collision sets are asked for below
        }
        startBuilds(ours, renderer, meshes);
        const int started = renderer.prepared;
        const int callsBefore = renderer.finishCalls;
        int differing = 0;
        const double began = static_cast<double>(GetTickCount64());
        for (size_t i = 0; i < handles.size(); ++i)
            if ((conform::vcall<void*>(ours.mdl(), mdl::GetVCollide, handles[i]) != nullptr) != hasCollision[i]) ++differing;
        const double took = static_cast<double>(GetTickCount64()) - began;
        expect(started >= meshes && differing == 0, "a collision set is there at once while the mesh of its model never finishes (%d builds, %d differ, %.0f ms for %zu models)", started,
               differing, took, handles.size());
        expect(renderer.finishCalls == callsBefore, "asking for a collision set finishes no mesh (%d calls)", renderer.finishCalls - callsBefore);

        int answered = 0;
        for (int i = 0; i < 200; ++i) answered += getHardware(ours, handles[static_cast<size_t>(i) % handles.size()]) != nullptr;
        for (int i = 0; i < 200; ++i) conform::vcall<void*>(ours.mdl(), mdl::GetVertexData, handles[static_cast<size_t>(i) % handles.size()]);
        expect(answered == 0 && renderer.finishCalls == callsBefore, "400 getters in one frame finish no mesh (%d calls, %d answered)", renderer.finishCalls - callsBefore, answered);
        renderer.neverFinish = false;
        settleAll(ours, 1);
        differing = 0;
        for (size_t i = 0; i < handles.size(); ++i) differing += (getHardware(ours, handles[i]) != nullptr) != hasMesh[i];
        expect(differing == 0, "the meshes are the ones LoadModel makes (%d differ)", differing);
        ours.image.shutdownAndDisconnect();
    }

    // One mesh by its header, the others in flight.
    {
        FakeStudioExt renderer;
        stock.world.setExtensions(&renderer, nullptr);
        OurImage ours;
        if (!bringUp(options, counter, ours, "")) { expect(false, "our DLL did not come up with the extension"); return; }
        renderer.pendingFinishes = 1000000;
        const std::vector<MdlHandle> handles = touch(ours, names);
        startBuilds(ours, renderer, meshes);
        renderer.pendingFinishes = 2;
        size_t wanted = 0;
        while (wanted < names.size() && !hasMesh[wanted]) ++wanted;
        const void* header = getHeader(ours, handles[wanted]);
        const auto callsBefore = renderer.finishCallsOf;
        const int publishedBefore = countPublished(ours, handles);
        const bool pendingBefore = loadingMesh(ours, handles[wanted]);
        void* const mesh = ours.extension->FinishHardwareData(header);
        int touched = 0, stillLoading = 0;
        for (const auto& [asked, calls] : renderer.finishCallsOf)
            if (asked != header && callsBefore.at(asked) != calls) ++touched;
        for (size_t i = 0; i < handles.size(); ++i) stillLoading += i != wanted && loadingMesh(ours, handles[i]);
        expect(pendingBefore && mesh && mesh == getHardware(ours, handles[wanted]) && !loadingMesh(ours, handles[wanted]), "the mesh asked for by its header is finished at once");
        expect(touched == 0 && countPublished(ours, handles) == publishedBefore + 1 && stillLoading == meshes - 1,
               "no other pending mesh is finished for it (%d touched, %d of %d still loading)", touched, stillLoading, meshes - 1);

        // A model nobody has asked the mesh of, one without a mesh, and a header the cache does not own.
        MdlHandle fresh = g64dc::kInvalidMdlHandle;
        void* freshMesh = nullptr;
        for (size_t i = names.size(); i < all.size() && !freshMesh; ++i) {
            fresh = conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, all[i].c_str());
            freshMesh = ours.extension->FinishHardwareData(getHeader(ours, fresh));
        }
        expect(freshMesh && freshMesh == getHardware(ours, fresh), "a mesh whose files were not read yet is read and finished at once");
        std::vector<uint8_t> copy(static_cast<const uint8_t*>(header), static_cast<const uint8_t*>(header) + ByteView(header, hdr::Size).i32(hdr::Length));
        expect(!ours.extension->FinishHardwareData(copy.data()) && !ours.extension->FinishHardwareData(nullptr), "a copy of a header and no header have no mesh");

        // MarkFrame alone brings the rest.
        int frames = 0;
        for (; frames < 2000 && countPublished(ours, handles) < meshes; ++frames) {
            conform::vcall<void>(ours.mdl(), mdl::MarkFrame);
            Sleep(1);
        }
        const DcStats stats = statsOf(ours);
        expect(countPublished(ours, handles) == meshes, "the frames finish the other meshes (%d of %d after %d frames; the longest build took %llu)", countPublished(ours, handles), meshes,
               frames, static_cast<unsigned long long>(stats.maxBuildFrames));
        expect(stats.buildsPending == 0 && stats.maxBuildFrames > 0 && stats.buildFrames >= stats.maxBuildFrames, "the statistics know how long the meshes waited");
        ours.image.shutdownAndDisconnect();
    }

    // Animation blocks with the budget for meshes used up, and one model's step per frame however long it takes.
    {
        FakeStudioExt renderer;
        renderer.pendingFinishes = 0;
        renderer.stepMilliseconds = 8;
        stock.world.setExtensions(&renderer, nullptr);
        OurImage ours;
        if (!bringUp(options, counter, ours, "")) { expect(false, "our DLL did not come up with the extension"); return; }
        MdlHandle animated = g64dc::kInvalidMdlHandle;
        int blocks = 0;
        for (const char* name : {"models/humans/male_shared.mdl", "models/player/m_anm.mdl", "models/alyx_animations.mdl", "models/combine_soldier_anims.mdl", "models/zombie/classic.mdl",
                                 "models/m_anm.mdl", "models/f_anm.mdl", "models/humans/female_shared.mdl"}) {
            const MdlHandle h = conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, name);
            const void* header = getHeader(ours, h);
            blocks = header ? ByteView(header, hdr::Size).i32(hdr::NumAnimBlocks) : 0;
            if (blocks > 1) { animated = h; break; }
        }
        expect(animated != g64dc::kInvalidMdlHandle, "a model with animation blocks was found");
        const std::vector<MdlHandle> handles = touch(ours, names);
        for (int i = 0; i < 400 && renderer.finishCalls == 0; ++i) {
            conform::vcall<void>(ours.mdl(), mdl::MarkFrame);
            Sleep(5);
        }
        if (animated != g64dc::kInvalidMdlHandle) {
            conform::vcall<void*>(ours.mdl(), mdl::GetAnimBlock, animated, 1);
            const int calls = renderer.finishCalls, published = countPublished(ours, handles);
            void* block = nullptr;
            for (int i = 0; i < 2000 && !block; ++i) {   // the same frame: only the read is waited for
                Sleep(1);
                block = conform::vcall<void*>(ours.mdl(), mdl::GetAnimBlock, animated, 1);
            }
            expect(block && renderer.finishCalls == calls, "an animation block is published while meshes wait for their budget (%d meshes ready, %d calls meanwhile)", published,
                   renderer.finishCalls - calls);
        }
        int most = 0;
        for (int i = 0; i < 2000 && countPublished(ours, handles) < meshes; ++i) {
            const int before = renderer.finishCalls;
            conform::vcall<void>(ours.mdl(), mdl::MarkFrame);
            most = (std::max)(most, renderer.finishCalls - before);
            Sleep(1);
        }
        expect(countPublished(ours, handles) == meshes && most == 1, "meshes that cost more than the budget come one a frame (%d ready, at most %d a frame)", countPublished(ours, handles), most);
        ours.image.shutdownAndDisconnect();
    }

    // A renderer that is not connected refuses the build.
    {
        FakeStudioExt renderer;
        renderer.refuseAll = true;
        stock.world.setExtensions(&renderer, nullptr);
        OurImage ours;
        if (!bringUp(options, counter, ours, "")) { expect(false, "our DLL did not come up with the extension"); return; }
        const int loadsBefore = g_loadModelCalls;
        const std::vector<MdlHandle> handles = touch(ours, names);
        settleAll(ours, 1);
        int differing = 0;
        for (size_t i = 0; i < handles.size(); ++i) differing += (getHardware(ours, handles[i]) != nullptr) != hasMesh[i];
        expect(renderer.refused >= meshes && g_loadModelCalls - loadsBefore >= meshes && differing == 0, "a refused build goes through LoadModel (%d refused, %d differ)", renderer.refused, differing);
        ours.image.shutdownAndDisconnect();
    }

    // In play a frame has time for one of these meshes. The one a getter just missed is that one, wherever it stands among the others.
    {
        FakeStudioExt renderer;
        renderer.neverFinish = true;
        stock.world.setExtensions(&renderer, nullptr);
        OurImage ours;
        if (!bringUp(options, counter, ours, "")) { expect(false, "our DLL did not come up with the extension"); return; }
        const std::vector<MdlHandle> handles = touch(ours, names);
        startBuilds(ours, renderer, meshes);
        renderer.neverFinish = false;
        renderer.pendingFinishes = 0;
        renderer.stepMilliseconds = 8;
        std::vector<size_t> withMesh;
        for (size_t i = 0; i < handles.size(); ++i)
            if (hasMesh[i]) withMesh.push_back(i);
        // Asked for from the back of the list and from its middle: not all of them can be the oldest build.
        int asked = 0, first = 0, alone = 0;
        for (const size_t pick : {withMesh.size() - 1, withMesh.size() / 2, withMesh.size() - 2, withMesh.size() / 3}) {
            if (pick >= withMesh.size()) continue;
            const MdlHandle wanted = handles[withMesh[pick]];
            if (!loadingMesh(ours, wanted)) continue;
            ++asked;
            const int publishedBefore = countPublished(ours, handles);
            const bool missed = getHardware(ours, wanted) == nullptr;
            conform::vcall<void>(ours.mdl(), mdl::MarkFrame);
            first += missed && getHardware(ours, wanted) != nullptr;
            alone += countPublished(ours, handles) == publishedBefore + 1;
        }
        expect(asked > 1 && first == asked && alone == asked, "the mesh a getter missed is the one the next frame finishes (%d asked, %d came first, %d came alone)", asked, first, alone);
        ours.image.shutdownAndDisconnect();
    }

    // A map load: no frame is marked, and the getter has the mesh as soon as its files are here.
    {
        FakeStudioExt renderer;
        renderer.pendingFinishes = 1000000;
        stock.world.setExtensions(&renderer, nullptr);
        OurImage ours;
        if (!bringUp(options, counter, ours, "")) { expect(false, "our DLL did not come up with the extension"); return; }
        conform::vcall<void>(ours.mdl(), mdl::BeginMapLoad);
        const std::vector<MdlHandle> handles = touch(ours, names);
        for (int i = 0; i < 2000 && renderer.prepared < meshes; ++i) {
            conform::vcall<void*>(ours.mdl(), mdl::GetVertexData, handles.back());
            conform::vcall<void*>(ours.mdl(), mdl::GetAnimBlock, handles.back(), 0);
            touch(ours, {names.back()});
            Sleep(5);
        }
        renderer.pendingFinishes = 2;
        int differing = 0;
        for (size_t i = 0; i < handles.size(); ++i) differing += (getHardware(ours, handles[i]) != nullptr) != hasMesh[i];
        expect(renderer.prepared >= meshes && differing == 0, "during a map load the getter finishes the mesh it is asked for (%d builds, %d differ)", renderer.prepared, differing);
        conform::vcall<void>(ours.mdl(), mdl::EndMapLoad);
        ours.image.shutdownAndDisconnect();
    }

    // A map load both the engine and the in-game module announce, and a getter that is the first to ask for its model: the engine
    // lights a static prop from the mesh it gets at that call and does not ask again.
    {
        FakeStudioExt renderer;
        stock.world.setExtensions(&renderer, nullptr);
        OurImage ours;
        if (!bringUp(options, counter, ours, "")) { expect(false, "our DLL did not come up with the extension"); return; }
        conform::vcall<void>(ours.mdl(), mdl::BeginMapLoad);
        conform::vcall<void>(ours.mdl(), mdl::BeginMapLoad);
        int differing = 0;
        for (size_t i = 0; i < names.size(); ++i) {
            const MdlHandle h = conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, names[i].c_str());
            differing += (getHardware(ours, h) != nullptr) != hasMesh[i];
        }
        expect(renderer.prepared >= meshes && differing == 0, "during a map load the first getter of a model reads and builds its mesh (%d builds, %d differ)", renderer.prepared, differing);
        conform::vcall<void>(ours.mdl(), mdl::EndMapLoad);

        // One EndMapLoad ends the load, however often it was begun: a model first asked for after it is built by the frames.
        int afterLoad = 0, answered = 0;
        const uint64_t waitsBefore = statsOf(ours).waits;
        for (size_t i = names.size(); i < all.size() && afterLoad < 4; ++i) {
            const MdlHandle h = conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, all[i].c_str());
            void* const mesh = getHardware(ours, h);
            if (!loadingMesh(ours, h)) continue;   // a model without a mesh
            ++afterLoad;
            answered += mesh != nullptr;
        }
        expect(afterLoad > 0 && answered == 0 && statsOf(ours).waits == waitsBefore, "after EndMapLoad the getter waits for no mesh (%d models, %d answered at once)", afterLoad, answered);
        conform::vcall<void>(ours.mdl(), mdl::EndMapLoad);   // the engine's own, after the in-game module's
        ours.image.shutdownAndDisconnect();
    }

    // A map load with a mesh no step finishes: the wait for it runs out after a minute (which this takes), and the next model's
    // getter does not wait.
    {
        FakeStudioExt renderer;
        renderer.neverFinish = true;
        renderer.stepMilliseconds = 1;
        stock.world.setExtensions(&renderer, nullptr);
        OurImage ours;
        if (!bringUp(options, counter, ours, "")) { expect(false, "our DLL did not come up with the extension"); return; }
        conform::vcall<void>(ours.mdl(), mdl::BeginMapLoad);
        int asked = 0, answered = 0;
        uint64_t waitsAfterFirst = 0;
        for (size_t i = 0; i < names.size() && asked < 2; ++i) {
            if (!hasMesh[i]) continue;
            const MdlHandle h = conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, names[i].c_str());
            answered += getHardware(ours, h) != nullptr;
            if (++asked == 1) waitsAfterFirst = statsOf(ours).waits;
        }
        expect(asked == 2 && answered == 0 && statsOf(ours).waits == waitsAfterFirst, "a mesh that is never built ends the waits of its map load (%d asked, %d answered)", asked, answered);
        conform::vcall<void>(ours.mdl(), mdl::EndMapLoad);
        ours.image.shutdownAndDisconnect();
    }
    stock.world.setExtensions(nullptr, nullptr);
    _putenv_s("G64_DC_MODE", "");
}

}   // namespace builds
