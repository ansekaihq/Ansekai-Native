// What comes from a server is read with care: packets of rooms that lie about their sizes, JSON that nests too deep or holds another type
// It prints "ok", or the check that failed and returns 1
#include "fields.hpp"
#include "net.hpp"
#include "server.hpp"
#include "wire.hpp"

#include <cstdio>
#include <string>

using ansekai::wire::Reader;
using ansekai::wire::Writer;
using json = nlohmann::json;
using test::check;

namespace
{
    bool broken(const std::string &packet)
    {
        try
        {
            Reader(packet).value();
            return false;
        }
        catch (const ansekai::wire::Broken &)
        {
            return true;
        }
    }

    bool packets()
    {
        json sent = {{"name", "cube"}, {"at", {{"$v", {1.0, 2.0, 3.0}}}}, {"list", {1, -2, 2.5, true, nullptr}}};
        Writer writer;

        writer.value(sent);

        // A text whose size takes the reader past the end of the packet, and one that takes it around to its start
        Writer past;
        Writer around;

        past.byte(5).varint(1000);
        around.byte(5).varint(UINT64_MAX - 5);

        std::string deep(64, '\x06');

        for (std::size_t at = 1; at < deep.size(); at += 2)
        {
            deep[at] = 1;
        }

        return check(Reader(writer.bytes()).value() == sent, "a value comes back as it went") && check(broken(past.bytes()), "a text longer than its packet") &&
               check(broken(around.bytes() + "some more bytes"), "a text whose size wraps around") && check(broken(deep + deep), "lists in lists without an end") &&
               check(broken(std::string(1, '\x06') + std::string(9, '\xff') + "\x01"), "a list that counts more than the packet holds");
    }

    bool fields()
    {
        std::string deep = std::string(100000, '[') + std::string(100000, ']');
        json odd = {{"text", 5}, {"count", "five"}, {"port", 70000}, {"flag", "yes"}, {"huge", UINT64_MAX}, {"list", {1}}};

        return check(ansekai::read_json(deep).is_discarded(), "JSON that nests too deep") &&
               check(!ansekai::read_json(std::string(200, '[') + "\"]\\\"[[\"" + std::string(200, ']')).is_discarded(), "brackets inside a text don't count") &&
               check(ansekai::read_json("{\"a\":").is_discarded(), "JSON that stops") &&
               check(ansekai::text_of(odd, "text").empty() && ansekai::whole_of(odd, "count", 7) == 7 && ansekai::port_of(odd, "port") == 0 && !ansekai::flag_of(odd, "flag") &&
                         ansekai::whole_of(odd, "huge", 3) == 3 && ansekai::number_of(odd, "list", 2) == 2,
                     "a field of another type gives its fallback") &&
               check(ansekai::field_of(json("text"), "any").is_null() && ansekai::text_of(json(), "any").empty(), "a field of something that has none") &&
               check(ansekai::write_json(json{{"name", "a\xff"
                                                       "b"}}) == "{\"name\":\"a\xEF\xBF\xBD"
                                                                 "b\"}",
                     "a text that isn't UTF-8 still reaches the game");
    }

    // insecure_tls counts for these hosts alone
    bool hosts()
    {
        bool ok = true;

        for (const char *host : {"localhost", "127.0.0.1", "127.8.9.10", "::1", "[::1]"})
        {
            ok = check(ansekai::net::loopback(host), std::string(host) + " is this machine") && ok;
        }

        for (const char *host : {"127.example.com", "127.0.0.1.example.com", "127.", "128.0.0.1", "::2", "localhost.example.com", "10.0.0.1", ""})
        {
            ok = check(!ansekai::net::loopback(host), std::string(host) + " isn't this machine") && ok;
        }

        return ok;
    }
} // namespace

int main()
{
    if (!packets() || !fields() || !hosts())
    {
        return 1;
    }

    std::puts("ok");
    return 0;
}
