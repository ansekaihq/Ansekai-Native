#include "storage.hpp"

#include "fields.hpp"

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>

#ifndef _WIN32
#include <stdlib.h>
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
    // It is always a new file with a name nobody knows before, the path gets the rest of its name: one that waits under it, or a link, is never written to
    bool write_private(std::filesystem::path &path, const std::string &text)
    {
#ifdef _WIN32
        std::random_device random;

        path += L"." + std::to_wstring(random()) + std::to_wstring(random());

        std::FILE *file = ::_wfopen(path.c_str(), L"wbx");

        if (!file)
        {
            return false;
        }

        bool done = std::fwrite(text.data(), 1, text.size(), file) == text.size();

        done = std::fclose(file) == 0 && done;
#else
        std::string name = path.string() + ".XXXXXX";
        int descriptor = ::mkstemp(name.data());

        if (descriptor < 0)
        {
            return false;
        }

        path = name;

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

        done = ::close(descriptor) == 0 && done;
#endif

        // Half a file doesn't stay behind with the token in it
        if (!done)
        {
            std::error_code problem;

            std::filesystem::remove(path, problem);
        }

        return done;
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
    json read = read_json(text.str());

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

    if (problem)
    {
        std::filesystem::remove(temporary, problem);
    }
}
