#pragma once

#include <nlohmann/json.hpp>

#include <mutex>
#include <string>

namespace ansekai
{
    // What stays on the device between runs of the game: the session and the server that holds the game
    class Storage
    {
    public:
        // An empty path keeps everything in memory, it is gone when the game closes
        explicit Storage(std::string path);

        nlohmann::json get(const std::string &key);

        // A null value removes the key
        void set(const std::string &key, const nlohmann::json &value);

    private:
        void write();

        std::string path_;
        nlohmann::json values_ = nlohmann::json::object();
        std::mutex mutex_;
    };
} // namespace ansekai
