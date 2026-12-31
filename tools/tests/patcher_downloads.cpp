// Exercise the real WinHTTP and worker paths with a private working directory.
// No installer payload, game directory, or user cache is needed.
#define wmain patcher_main
#include "../../src/patcher/main.cpp"
#undef wmain

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && !wcscmp(argv[1], L"--decoder")) {
        // Exercise the portable path with synthetic Cabinet data even
        // when the release mirror isn't available.
        const auto& cab = Cabinet();
        void* compressor = nullptr;
        if (!cab.ok || !cab.CreateCompressor(kLzms, nullptr, &compressor)) return 2;
        std::vector<BYTE> raw(3 * 65536 + 1234), compressed(raw.size() * 2), got(raw.size());
        for (size_t i = 0; i < raw.size(); ++i) raw[i] = static_cast<BYTE>(i * 7);
        SIZE_T size = 0;
        const bool ok = cab.Compress(compressor, raw.data(), raw.size(),
                                     compressed.data(), compressed.size(), &size) != FALSE;
        cab.CloseCompressor(compressor);
        if (!ok || size <= 28 || size >= raw.size()) return 2;
        TextureDecoder portable(false);
        auto decode = [&](size_t n) {
            return portable.Decode(compressed.data(), n, got.data(), got.size());
        };
        if (!decode(size) || got != raw || decode(size - 1) || decode(size + 1) || decode(23))
            return 1;
        PutLe<uint32_t>(compressed.data() + 24, UINT32_MAX);
        if (decode(size)) return 1;
        PutLe<uint64_t>(compressed.data() + 16, 0);
        return decode(size) ? 1 : 0;
    }
    // Optional, read-only check against a staged release. Always take the
    // portable path even on a host with a working Cabinet implementation.
    if (argc == 3 && !wcscmp(argv[1], L"--mirror")) {
        const Manifest manifest = LocalManifest(argv[2]);
        if (!manifest.ok || !manifest.textures.present) return 2;
        std::atomic<unsigned> next{0}, errors{0};
        auto check = [&]() {
            TextureDecoder decoder(false);
            std::vector<BYTE> content;
            for (;;) {
                const unsigned i = next++;
                if (i >= manifest.textures.files.size()) break;
                const auto& f = manifest.textures.files[i];
                BYTE digest[32] = {};
                const auto path = Join(Join(argv[2], kTexMirrorDir), Utf8ToWide(f.sha256));
                if (!ReadTexObject(path, decoder, &content, f.size) ||
                    !Sha256Digest(content.data(), content.size(), digest) ||
                    HexEncode(digest, 32) != f.sha256) {
                    if (++errors <= 12) PrintError(L"FAIL %hs %hs\n", f.path.c_str(), f.sha256.c_str());
                }
            }
        };
        std::vector<std::thread> workers;
        for (int i = 0; i < 8; ++i) workers.emplace_back(check);
        for (auto& t : workers) t.join();
        Print(L"Portable decoder: %zu files, %u failures\n", manifest.textures.files.size(), errors.load());
        return errors ? 1 : 0;
    }
    const bool cancel = argc == 6 && !wcscmp(argv[5], L"cancel");
    if (argc != 5 && !cancel) return 2;
    const std::wstring base = argv[1];
    const std::string sha = WideToUtf8(argv[2]);
    const uint64_t size = _wtoi64(argv[3]);
    const int copies = _wtoi(argv[4]);
    if (!copies) {
        Url url;
        if (!ParseUrl(base + L"movie", &url)) return 2;
        std::wstring error;
        if (HttpFetchFile(url, L".", L"movie", size, sha, &error)) return 0;
        PrintError(L"%ls\n", error.c_str());
        return 1;
    }

    Manifest::Textures tex;
    for (int i = 0; i < copies; ++i) {
        tex.files.push_back({"mw4patch-hd-textures/" + std::to_string(i) + ".dds", sha, size});
    }
    if (cancel) {
        // Seed a second object in the mirror so an update has already
        // replaced a file when we cancel the stalled shared download.
        std::vector<BYTE> data(kTexObjHeaderSize + 1);
        memcpy(data.data(), kTexObjMagic, sizeof(kTexObjMagic));
        PutLe<uint64_t>(data.data() + 12, 1);
        std::string id;
        if (!Sha256Bytes(data.data() + kTexObjHeaderSize, 1, id) ||
            !CreateDirectoryW(kTexMirrorDir, nullptr) ||
            !WriteFileAll(Join(kTexMirrorDir, Utf8ToWide(id)), data.data(), data.size(), CREATE_NEW))
            return 2;
        tex.files[0].sha256 = id;
        tex.files[0].size = 1;
    }
    const TexPlan plan = PlanTextureFiles(L".", tex, L"textures");
    std::set<std::wstring> keep;
    std::vector<FileChange> changes;
    if (cancel) {
        bool cancelled = false;
        const auto part = Join(L"cache", Utf8ToWide(sha) + L".mw4patch-part");
        std::thread button([&] {
            for (int i = 0; i < 300; ++i) {
                WIN32_FILE_ATTRIBUTE_DATA a{};
                if (GetFileAttributesExW(part.c_str(), GetFileExInfoStandard, &a) &&
                    a.nFileSizeLow && FileExists(L"mw4patch-hd-textures\\0.dds.mw4patch-old"))
                    break;
                Sleep(10);
            }
            CancelTextures();
        });
        const bool ok = InstallTextureFiles(L".", L".", L"cache", tex, plan, true, base,
                                            &keep, &changes, &cancelled);
        button.join();
        return !ok && cancelled && !CancelTextures() && changes[0].installed &&
               UndoTextures(L".", changes) ? 0 : 1;
    }
    return InstallTextureFiles(L".", L".", L"cache", tex, plan, true, base, &keep, &changes)
               ? 0 : 1;
}
