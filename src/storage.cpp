#include "storage.hpp"

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/**
 * Usings
 */
using ansekai::Storage;
using json = nlohmann::json;

namespace
{
    // The path is UTF-8 on every platform, Windows would read it in the code page of the machine otherwise
    std::filesystem::path path_of(const std::string &text)
    {
        return std::filesystem::path(std::u8string(text.begin(), text.end()));
    }

    // The file holds the token of the player, only its user reads it. On Windows the folder of the user already keeps others out
    bool write_private(const std::filesystem::path &path, const std::string &text)
    {
#ifdef _WIN32
        std::ofstream file(path, std::ios::binary | std::ios::trunc);

        file << text;

        return static_cast<bool>(file);
#else
        int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

        if (descriptor < 0)
        {
            return false;
        }

        // A file left from before keeps its mode through O_TRUNC
        bool done = ::fchmod(descriptor, 0600) == 0;

        for (std::size_t written = 0; done && written < text.size();)
        {
            ssize_t count = ::write(descriptor, text.data() + written, text.size() - written);

            if (count < 0 && errno == EINTR)
            {
                continue;
            }

            done = count > 0;
            written += done ? static_cast<std::size_t>(count) : 0;
        }

        return ::close(descriptor) == 0 && done;
#endif
    }
} // namespace

/**
 * Constructor
 */
Storage::Storage(std::string path) : path_(std::move(path))
{
    if (path_.empty())
    {
        return;
    }

    std::ifstream file(path_of(path_), std::ios::binary);
    std::stringstream text;

    text << file.rdbuf();

    // A broken file is an empty one, the player only signs in again
    json read = json::parse(text.str(), nullptr, false);

    if (read.is_object())
    {
        values_ = std::move(read);
    }
}

json Storage::get(const std::string &key)
{
    std::lock_guard lock(mutex_);
    auto found = values_.find(key);

    return found == values_.end() ? json() : *found;
}

void Storage::set(const std::string &key, const json &value)
{
    std::lock_guard lock(mutex_);

    if (value.is_null())
    {
        values_.erase(key);
    }
    else
    {
        values_[key] = value;
    }

    write();
}

// The new file is written next to the old one and takes its place, a crash halfway leaves the old one
void Storage::write()
{
    if (path_.empty())
    {
        return;
    }

    auto path = path_of(path_);
    auto temporary = path;
    std::error_code problem;

    temporary += ".tmp";

    if (path.has_parent_path())
    {
        std::filesystem::create_directories(path.parent_path(), problem);
    }

    if (!write_private(temporary, values_.dump()))
    {
        return;
    }

    std::filesystem::rename(temporary, path, problem);
}
