#include "storage.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>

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

    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);

        file << values_.dump();

        if (!file)
        {
            return;
        }
    }

    std::filesystem::rename(temporary, path, problem);
}
