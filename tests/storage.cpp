// The session file holds the token of the player: only its user reads it, also when a file of an older version was open to everyone,
// and it is always written as a new file, never through a link that waits under a name of it.
// It prints "ok" or what failed, on Windows the folder of the user already keeps others out
#include "storage.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace
{
    bool private_file(const std::filesystem::path &path)
    {
        struct stat info{};

        return stat(path.c_str(), &info) == 0 && (info.st_mode & 077) == 0;
    }
} // namespace

int main()
{
    umask(022);

    auto folder = std::filesystem::temp_directory_path() / ("ansekai-storage-" + std::to_string(getpid()));
    auto path = folder / "session.json";

    std::filesystem::create_directories(folder);

    {
        ansekai::Storage storage(path.string());

        storage.set("session", "a token");
    }

    if (!private_file(path))
    {
        std::puts("a new session file can be read by other users");
        return 1;
    }

    // A file an older version left open to everyone is closed with the next write
    std::filesystem::permissions(path, std::filesystem::perms::others_read | std::filesystem::perms::group_read, std::filesystem::perm_options::add);

    {
        ansekai::Storage storage(path.string());

        if (storage.get("session") != "a token")
        {
            std::puts("the session isn't read back");
            return 1;
        }

        storage.set("session", "another token");
    }

    if (!private_file(path))
    {
        std::puts("an old session file stays open to other users");
        return 1;
    }

    // Links to another file wait under the names next to the session file, and one stands in its place
    auto other = folder / "other.txt";

    std::ofstream(other) << "kept";
    std::filesystem::create_symlink(other, folder / "session.json.tmp");
    std::filesystem::remove(path);
    std::filesystem::create_symlink(other, path);

    {
        ansekai::Storage storage(path.string());

        storage.set("session", "a third token");
    }

    std::string kept;

    std::getline(std::ifstream(other) >> std::ws, kept);

    if (kept != "kept" || std::filesystem::is_symlink(path) || !private_file(path) || ansekai::Storage(path.string()).get("session") != "a third token")
    {
        std::puts("the session was written through a link");
        return 1;
    }

    // The session file, the other one and the link nobody took, nothing half written stays
    if (std::distance(std::filesystem::directory_iterator(folder), std::filesystem::directory_iterator()) != 3)
    {
        std::puts("a file stays behind next to the session");
        return 1;
    }

    std::filesystem::remove_all(folder);
    std::puts("ok");

    return 0;
}
