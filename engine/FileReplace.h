#pragma once

#include <array>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace OpenYAMM::Engine
{
// Moves `source` onto `target`, replacing whatever the target holds.
//
// POSIX rename(2) replaces an existing target. The console's filesystem (FatFs behind devoptab) answers with "File
// exists" instead, so every "write a temporary, then move it into place" on the Switch failed silently: the temporary
// was written and the save itself never appeared.
//
// std::filesystem::copy_file is not a way out either: on this devoptab it fails as well, and it reports the failure
// with its own error while this function keeps the rename's, so the log showed "File exists" for a step that never
// ran. The fallback below copies the bytes with plain streams, which FatFs does honour on an existing file, and only
// then drops the temporary.
inline bool replaceFile(const std::filesystem::path &source, const std::filesystem::path &target,
    std::error_code &error)
{
    error.clear();
    std::filesystem::rename(source, target, error);

    if (!error)
    {
        return true;
    }

    const std::error_code renameError = error;

    std::error_code copyError;
    std::filesystem::copy_file(source, target, std::filesystem::copy_options::overwrite_existing, copyError);

    if (!copyError)
    {
        std::error_code removeError;
        std::filesystem::remove(source, removeError);
        error.clear();
        return true;
    }

    std::ifstream in(source, std::ios::binary);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);

    if (!in.is_open() || !out.is_open())
    {
        error = renameError;
        return false;
    }

    // 16 KiB keeps the loop cheap without putting a large buffer on the writer thread's stack.
    std::array<char, 16 * 1024> buffer = {};
    bool copied = true;

    while (in)
    {
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize got = in.gcount();

        if (got <= 0)
        {
            break;
        }

        out.write(buffer.data(), got);

        if (!out)
        {
            copied = false;
            break;
        }
    }

    out.flush();
    const bool flushed = out.good();
    out.close();
    in.close();

    if (!copied || !flushed)
    {
        // The target now holds a partial copy; say so with the rename's error, which names the path.
        error = renameError;
        return false;
    }

    std::error_code removeError;
    std::filesystem::remove(source, removeError);
    error.clear();
    return true;
}
} // namespace OpenYAMM::Engine
