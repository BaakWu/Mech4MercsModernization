// Exercise the real WinHTTP and worker paths with a private working directory.
// No installer payload, game directory, or user cache is needed.
#define wmain patcher_main
#include "../../src/patcher/main.cpp"
#undef wmain

int wmain(int argc, wchar_t** argv) {
    if (argc != 5) return 2;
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
    const TexPlan plan = PlanTextureFiles(L".", tex, L"textures");
    std::set<std::wstring> keep;
    std::vector<FileChange> changes;
    return InstallTextureFiles(L".", L".", L"cache", tex, plan, true, base, &keep, &changes)
               ? 0 : 1;
}
