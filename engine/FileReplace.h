#pragma once

#include <filesystem>
#include <system_error>

namespace OpenYAMM::Engine
{
// Moves `source` onto `target`, replacing whatever the target holds.
//
// POSIX rename(2) replaces an existing target. The console's filesystem (FatFs behind devoptab) answers with "File
// exists" instead, so every "write a temporary, then move it into place" on the Switch failed silently: the temporary
// was written and the save itself never appeared. The copy fallback does the same job in the order that never leaves
// the slot empty: the target keeps its old content until the new file has been copied over it.
inline bool replaceFile(const std::filesystem::path &source, const std::filesystem::path &target,
    std::error_code &error)
{
    error.clear();
    std::filesystem::rename(source, target, error);

    if (!error)
    {
        return true;
    }

    std::error_code copyError;
    std::filesystem::copy_file(source, target, std::filesystem::copy_options::overwrite_existing, copyError);

    if (copyError)
    {
        // Keep the rename's error: it names the path the caller was replacing and why the filesystem refused.
        return false;
    }

    std::error_code removeError;
    std::filesystem::remove(source, removeError);
    error.clear();
    return true;
}
} // namespace OpenYAMM::Engine
