#pragma once
// Constructor-safe native paths: no Qt dependency and no frontend-owned global
// std::string has to have run its dynamic initializer before these functions.
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <string>
#include <sys/stat.h>

extern "C" const char *sceKernelGetFsSandboxRandomWord();

namespace rpcs3::ps5::native_paths {
inline void ensure_directory(const std::string &path)
{
    struct stat info{};
    if ((::mkdir(path.c_str(), 0777) != 0 && errno != EEXIST)
        || ::stat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
        std::fprintf(stderr, "RPCS3 PS5: data directory unavailable: %s (errno %d)\n", path.c_str(), errno);
        std::abort();
    }
}
inline std::string directory(std::string path)
{
    if (path.empty() || path.front() != '/') {
        std::fprintf(stderr, "RPCS3 PS5: expected an absolute native directory: %s\n", path.c_str());
        std::abort();
    }
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    if (path.back() != '/') path += '/';
    return path;
}
inline const std::string &app_directory();

inline std::string title_namespace()
{
    const auto marker = app_directory() + "recompiler-title.id";
    if (auto* file = std::fopen(marker.c_str(), "rb"))
    {
        char raw[12];
        const auto size = std::fread(raw, 1, sizeof(raw), file);
        const bool error = std::ferror(file) != 0;
        std::fclose(file);
        std::string id(raw, size);
        if (id.ends_with("\r\n"))
            id.resize(id.size() - 2);
        else if (id.ends_with('\n'))
            id.pop_back();

        bool valid = !error && id.size() == 9;
        for (std::size_t i = 0; valid && i < id.size(); ++i)
            valid = i < 4 ? id[i] >= 'A' && id[i] <= 'Z' : id[i] >= '0' && id[i] <= '9';
        if (valid)
            return id;
        std::fputs("RECOMPILER_DATA_SCOPE: invalid title marker\n", stderr);
        std::abort();
    }
    if (errno != ENOENT)
    {
        std::fprintf(stderr, "RECOMPILER_DATA_SCOPE: cannot read title marker (errno %d)\n", errno);
        std::abort();
    }
    return {};
}

inline const std::string &data_directory()
{
    static const std::string path = [] {
        const char *value = std::getenv("RPCS3_PS5_DATA_ROOT");
        auto root = directory(value && *value ? value : "/data/rpcs3-recompiler");
        const auto title = title_namespace();
        ensure_directory(root);
        if (!title.empty())
        {
            root += title + '/';
            ensure_directory(root);
        }
        return root;
    }();
    return path;
}
inline const std::string &cache_directory()
{
    static const std::string path = [] {
        auto root = data_directory() + "cache/";
        ensure_directory(root);
        return root;
    }();
    return path;
}
inline const std::string &app_directory()
{
    static const std::string path = [] {
        auto exists = [](const std::string &candidate) {
            struct stat info{};
            return ::stat(candidate.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
        };
        const char *value = std::getenv("RPCS3_PS5_APP_ROOT");
        std::string root = value && *value ? value : "/app0";
        if (!exists(root)) {
            const char *word = sceKernelGetFsSandboxRandomWord();
            if (word && *word) root = std::string("/mnt/sandbox/") + word + "/app0";
            if (!exists(root)) {
                std::fprintf(stderr, "RPCS3 PS5: native application mount unavailable: %s\n", root.c_str());
                std::abort();
            }
        }
        return directory(root);
    }();
    return path;
}
}
