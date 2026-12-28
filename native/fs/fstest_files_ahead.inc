// Files read ahead of their opens (files_ahead.h, held_files.h): what an open gives must be what it gives without them.
// Included by fstest.cpp.

struct AheadBatch {
    explicit AheadBatch(const Api& api) : files(static_cast<const FilesAhead*>(api.callMain<void*>(slot::QueryInterface, kFilesAheadName))) {}

    // Gives the threads time to read everything, so that the counts below are certain.
    void beginAndSettle(const std::vector<FileWant>& wants) const {
        files->begin(wants.data(), static_cast<uint32_t>(wants.size()));
        Sleep(300);
    }
    FilesAheadStats end() const {
        FilesAheadStats stats{};
        expect(files->end(&stats), "end of a batch");
        return stats;
    }

    const FilesAhead* files;
};

FileWant wantAhead(const char* name) { return {name, "AHEAD", nullptr, nullptr}; }

FILETIME lastWriteOf(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA data = {};
    GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data);
    return data.ftLastWriteTime;
}

void setLastWrite(const std::string& path, const FILETIME& time) {
    const HANDLE file = CreateFileA(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    expect(file != INVALID_HANDLE_VALUE && SetFileTime(file, nullptr, nullptr, &time), "set a file's time");
    CloseHandle(file);
}

void writeThrough(const Api& api, const char* name, const std::string& content) {
    void* file = api.open(name, "wb", "AHEAD");
    expect(file != nullptr, std::string("write ") + name);
    if (!file) return;
    api.write(content.data(), static_cast<int>(content.size()), file);
    api.close(file);
}

void testFilesAheadServed(const Api& api, const AheadBatch& ahead, const std::string& dir) {
    writeFile(dir + "\\a.lua", "first\r\nsecond\r\n");
    writeFile(dir + "\\empty.lua", "");
    writeFile(dir + "\\big.lua", patternBytes(60000, 7));
    writeFile(dir + "\\other\\own.lua", "by its own name");
    ahead.beginAndSettle({wantAhead("a.lua"), wantAhead("empty.lua"), wantAhead("big.lua"), wantAhead("a.lua"),
                          {"gone.lua", "AHEAD", "own.lua", "AHEADOWN"}, wantAhead("nowhere.lua")});
    expect(api.exists("a.lua", "AHEAD") && !api.exists("gone.lua", "AHEAD"), "FileExists asks the disk");
    TestBuffer buffer(0);
    expect(readFileInto(api, "a.lua", "AHEAD", buffer.buffer), "ReadFile of a file read ahead");
    expectText(buffer.contents(), "first\r\nsecond\r\n", "its bytes");
    expectText(api.readAll("a.lua", "AHEAD"), "first\r\nsecond\r\n", "the second open reads the file");
    expectText(api.readAll("empty.lua", "AHEAD"), "", "an empty file opens and has no bytes");
    void* file = api.open("big.lua", "rb", "AHEAD");
    expect(file != nullptr && api.sizeOfHandle(file) == 60000, "size of a file read ahead");
    if (file) {
        char bytes[100];
        api.seek(file, 59950, SeekOrigin::Head);
        expect(api.read(bytes, sizeof bytes, file) == 50 && api.atEnd(file), "a read past the end stops at the end");
        expect(std::memcmp(bytes, patternBytes(60000, 7).data() + 59950, 50) == 0, "the bytes after a seek");
        api.close(file);
    }
    expect(api.open("gone.lua", "rb", "AHEAD") == nullptr, "a file that is not there is not found");
    expectText(api.readAll("own.lua", "AHEADOWN"), "by its own name", "the second name");
    const FilesAheadStats stats = ahead.end();
    expectEqual(stats.wanted, 5u, "a file named twice counts once");
    expect(stats.read == 4 && stats.used == 4 && stats.missing == 1, "four files read and used, one missing");
    FilesAheadStats none;
    expect(!ahead.files->end(&none), "no batch is left");

    ahead.beginAndSettle({wantAhead("a.lua")});
    expectText(api.readAll("a.lua", "AHEAD", "rt"), "first\nsecond\n", "text mode translates as for a file on disk");
    expectEqual(ahead.end().used, 1u, "from memory");
}

// Every case leaves size and time of the file as they were where it can, so only the drop itself gives the new content.
void testFilesAheadChanged(const Api& api, const AheadBatch& ahead, const std::string& dir) {
    for (const char* name : {"written.lua", "removed.lua", "replaced.lua", "outside.lua", "open.lua"}) writeFile(dir + "\\" + name, "old content");
    writeFile(dir + "\\source.lua", "new content");
    const FILETIME sourceTime = lastWriteOf(dir + "\\source.lua");
    setLastWrite(dir + "\\replaced.lua", sourceTime);
    const FILETIME writtenTime = lastWriteOf(dir + "\\written.lua");
    void* const stillOpen = api.open("open.lua", "ab", "AHEAD");
    ahead.beginAndSettle({wantAhead("written.lua"), wantAhead("removed.lua"), wantAhead("replaced.lua"), wantAhead("outside.lua"), wantAhead("open.lua"),
                          wantAhead("later.lua")});

    writeThrough(api, "WRITTEN.lua", "new content");
    setLastWrite(dir + "\\written.lua", writtenTime);
    expectText(api.readAll("written.lua", "AHEAD"), "new content", "a file written since is read again, whatever its time says");
    expect(api.callMain<bool>(slot::RemoveFile, "removed.lua", "AHEAD"), "remove");
    expect(api.open("removed.lua", "rb", "AHEAD") == nullptr, "a removed file is gone");
    expect(api.callMain<bool>(slot::RemoveFile, "replaced.lua", "AHEAD"), "remove");
    expect(api.callMain<bool>(slot::RenameFile, "source.lua", "replaced.lua", "AHEAD"), "rename over the name");
    expectText(api.readAll("replaced.lua", "AHEAD"), "new content", "a file renamed to the name is read");
    writeFile(dir + "\\outside.lua", "changed by another program");
    expectText(api.readAll("outside.lua", "AHEAD"), "changed by another program", "another size or time is another file");
    api.write("+", 1, stillOpen);
    api.close(stillOpen);
    expectText(api.readAll("open.lua", "AHEAD"), "old content+", "a file being written is not held");
    writeFile(dir + "\\later.lua", "made later");
    expectText(api.readAll("later.lua", "AHEAD"), "made later", "a missing file that appears is found");
    expectEqual(ahead.end().used, 0u, "nothing old was handed out");
}

// The game asks at once, in the same order, while another thread writes some of the files through the file system.
void testFilesAheadRace(const Api& api, const AheadBatch& ahead, const std::string& dir) {
    constexpr int kFiles = 1500;
    std::vector<std::string> names;
    std::vector<FileWant> wants;
    for (int i = 0; i < kFiles; ++i) {
        names.push_back("race" + std::to_string(i) + ".lua");
        writeFile(dir + "\\" + names.back(), patternBytes(200 + i, i));
    }
    for (const std::string& name : names) wants.push_back(wantAhead(name.c_str()));
    ahead.files->begin(wants.data(), kFiles);
    std::vector<std::atomic<bool>> rewritten(kFiles);
    std::thread writer([&] {
        for (int i = kFiles - 1; i > 0; i -= 7) {
            writeThrough(api, names[i].c_str(), patternBytes(200 + i, i + 1));
            rewritten[i] = true;
        }
    });
    int wrong = 0;
    for (int i = 0; i < kFiles / 2; ++i) {
        if (i % 7 == (kFiles - 1) % 7) continue;   // the writer's
        wrong += api.readAll(names[i].c_str(), "AHEAD") != patternBytes(200 + i, i);
    }
    writer.join();
    for (int i = kFiles / 2; i < kFiles; ++i) wrong += api.readAll(names[i].c_str(), "AHEAD") != patternBytes(200 + i, rewritten[i] ? i + 1 : i);
    expectEqual(wrong, 0, "every open gives the file as it is at that moment");
    const FilesAheadStats stats = ahead.end();
    expect(stats.used <= stats.read && stats.read + stats.askedFirst <= stats.wanted, "the counts add up");
    printf("  %u read by %u threads, %u used, %u opened first by the caller, %.1f ms waited\n", stats.read, stats.threads, stats.used, stats.askedFirst, stats.waitedMs);

    ahead.files->begin(wants.data(), kFiles);
    ahead.end();   // with threads in the middle of it
    expectText(api.readAll(names[0].c_str(), "AHEAD"), patternBytes(200, 0), "an open after an early end");
}

void testFilesAhead(const Api& api, const Tree& tree) {
    section("files read ahead of their opens");
    const std::string dir = tree.root + "\\ahead";
    fs::create_directories(dir);
    api.addSearchPath(dir, "AHEAD");
    api.addSearchPath(dir + "\\other", "AHEADOWN");
    const AheadBatch ahead(api);
    expect(ahead.files && ahead.files->size == sizeof(FilesAhead), "the service is offered");
    if (!ahead.files) return;
    testFilesAheadServed(api, ahead, dir);
    testFilesAheadChanged(api, ahead, dir);
    testFilesAheadRace(api, ahead, dir);
}
