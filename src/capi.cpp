#include "ansekai/ansekai.h"

#include "client.hpp"

#include <cstddef>
#include <cstring>
#include <memory>

/**
 * Usings
 */
using ansekai::Client;
using ansekai::Result;
using ansekai::Session;
using json = nlohmann::json;

struct ansekai_client
{
    std::unique_ptr<Client> client;
};

namespace
{
    // A field of the options is read only when the game that filled them knew about it
    template <typename Field>
    bool has(const ansekai_options *options, const Field *field)
    {
        auto end = reinterpret_cast<const char *>(field) - reinterpret_cast<const char *>(options) + sizeof(Field);

        return options->size >= static_cast<std::size_t>(end);
    }

    std::string text(const char *value)
    {
        return value ? value : "";
    }

    // The answer reaches the game as a C struct, its strings live as long as the callback runs
    ansekai::Done adapt(ansekai_callback callback, void *user)
    {
        return [callback, user](const Result &result) {
            if (!callback)
            {
                return;
            }

            ansekai_result answer{};

            answer.request = result.request;
            answer.status = result.status;
            answer.error = result.error.empty() ? nullptr : result.error.c_str();
            answer.retry_after = result.retry_after;
            answer.body = result.body.c_str();
            answer.protocol = result.protocol.c_str();
            callback(user, &answer);
        };
    }

    uint64_t start(ansekai_client *client, const char *method, json params, Session session, ansekai_callback callback, void *user)
    {
        if (!client || !client->client)
        {
            return 0;
        }

        try
        {
            return client->client->call(method, std::move(params), session, adapt(callback, user));
        }
        catch (...)
        {
            return 0;
        }
    }

    json account(const char *email, const char *password)
    {
        return {{"email", text(email)}, {"password", text(password)}};
    }
} // namespace

const char *ansekai_version(void)
{
    return "0.1.0";
}

void ansekai_options_init(ansekai_options *options)
{
    if (!options)
    {
        return;
    }

    std::memset(options, 0, sizeof(*options));
    options->size = sizeof(*options);
    options->timeout_ms = 10000;
    options->threads = 3;
}

ansekai_client *ansekai_create(const ansekai_options *options)
{
    if (!options || options->size < offsetof(ansekai_options, storage_path))
    {
        return nullptr;
    }

    try
    {
        ansekai::Options settings;

        settings.url = text(options->url);
        settings.game_key = text(options->game_key);

        if (has(options, &options->storage_path))
        {
            settings.storage_path = text(options->storage_path);
        }

        if (has(options, &options->timeout_ms) && options->timeout_ms > 0)
        {
            settings.timeout_ms = options->timeout_ms;
        }

        if (has(options, &options->threads) && options->threads > 0)
        {
            settings.threads = options->threads;
        }

        if (has(options, &options->ca_pem))
        {
            settings.ca_pem = text(options->ca_pem);
        }

        if (has(options, &options->insecure_tls))
        {
            settings.insecure_tls = options->insecure_tls != 0;
        }

        auto client = std::make_unique<Client>(std::move(settings));

        if (!client->problem().empty())
        {
            return nullptr;
        }

        return new ansekai_client{std::move(client)};
    }
    catch (...)
    {
        return nullptr;
    }
}

void ansekai_destroy(ansekai_client *client)
{
    delete client;
}

int ansekai_poll(ansekai_client *client)
{
    if (!client || !client->client)
    {
        return 0;
    }

    try
    {
        return client->client->poll();
    }
    catch (...)
    {
        return 0;
    }
}

uint64_t ansekai_call(ansekai_client *client, const char *method, const char *params, ansekai_callback callback, void *user)
{
    json body = params ? json::parse(params, nullptr, false) : json::object();

    if (!method || body.is_discarded() || !body.is_object())
    {
        return 0;
    }

    std::string name = method;

    // The calls of auth change the session, they take the same road as their own functions
    Session session = name == "auth.register" || name == "auth.login" || name == "auth.guest" ? Session::Start
                      : name == "auth.upgrade"                                                ? Session::Upgrade
                      : name == "auth.logout"                                                 ? Session::End
                      : name == "auth.me"                                                     ? Session::Me
                                                                                              : Session::None;

    return start(client, method, std::move(body), session, callback, user);
}

uint64_t ansekai_register(ansekai_client *client, const char *email, const char *password, ansekai_callback callback, void *user)
{
    return start(client, "auth.register", account(email, password), Session::Start, callback, user);
}

uint64_t ansekai_login(ansekai_client *client, const char *email, const char *password, ansekai_callback callback, void *user)
{
    return start(client, "auth.login", account(email, password), Session::Start, callback, user);
}

uint64_t ansekai_guest(ansekai_client *client, ansekai_callback callback, void *user)
{
    return start(client, "auth.guest", json::object(), Session::Start, callback, user);
}

uint64_t ansekai_upgrade(ansekai_client *client, const char *email, const char *password, ansekai_callback callback, void *user)
{
    return start(client, "auth.upgrade", account(email, password), Session::Upgrade, callback, user);
}

uint64_t ansekai_logout(ansekai_client *client, ansekai_callback callback, void *user)
{
    return start(client, "auth.logout", json::object(), Session::End, callback, user);
}

uint64_t ansekai_me(ansekai_client *client, ansekai_callback callback, void *user)
{
    return start(client, "auth.me", json::object(), Session::Me, callback, user);
}

void ansekai_on_session(ansekai_client *client, ansekai_session_callback callback, void *user)
{
    if (!client || !client->client)
    {
        return;
    }

    try
    {
        if (!callback)
        {
            client->client->on_session(nullptr);
            return;
        }

        client->client->on_session([callback, user](ansekai::SessionChange change, const std::string &player, const std::string &error) {
            ansekai_session_change heard{static_cast<int>(change), player.empty() ? nullptr : player.c_str(), error.empty() ? nullptr : error.c_str()};

            callback(user, &heard);
        });
    }
    catch (...)
    {
    }
}

uint64_t ansekai_subscribe(ansekai_client *client, const char *path, ansekai_change_callback callback, void *user)
{
    if (!client || !client->client || !callback)
    {
        return 0;
    }

    try
    {
        return client->client->realtime().subscribe(text(path), [callback, user](const ansekai::Change &change) {
            ansekai_change heard{change.subscription, change.path.c_str(), change.value.c_str(), change.deleted ? 1 : 0, change.revision};

            callback(user, &heard);
        });
    }
    catch (...)
    {
        return 0;
    }
}

void ansekai_unsubscribe(ansekai_client *client, uint64_t subscription)
{
    if (client && client->client)
    {
        try
        {
            client->client->realtime().unsubscribe(subscription);
        }
        catch (...)
        {
        }
    }
}

const char *ansekai_protocol(ansekai_client *client, const char *module)
{
    if (!client || !client->client || !module)
    {
        return "http";
    }

    try
    {
        // A static text, the game may keep it
        std::string protocol = client->client->protocol_of(module);

        return protocol == "websocket" ? "websocket" : protocol == "webtransport" ? "webtransport" : protocol == "tcp" ? "tcp" : protocol == "udp" ? "udp" : "http";
    }
    catch (...)
    {
        return "http";
    }
}

namespace
{
    // JSON from the game, a broken one is refused before anything goes out
    std::optional<json> parsed(const char *text)
    {
        json value = json::parse(text ? text : "null", nullptr, false);

        return value.is_discarded() ? std::nullopt : std::optional<json>(std::move(value));
    }

    size_t copy_out(const std::string &text, char *buffer, size_t size)
    {
        if (buffer && size > 0)
        {
            std::size_t copied = std::min(size - 1, text.size());

            std::memcpy(buffer, text.data(), copied);
            buffer[copied] = '\0';
        }

        return text.size() + 1;
    }
} // namespace

uint64_t ansekai_match(ansekai_client *client, const char *template_name, const char *region, ansekai_callback callback, void *user)
{
    if (!client || !client->client || !template_name)
    {
        return 0;
    }

    try
    {
        return client->client->match(template_name, text(region), adapt(callback, user));
    }
    catch (...)
    {
        return 0;
    }
}

void ansekai_cancel_match(ansekai_client *client)
{
    if (client && client->client)
    {
        client->client->cancel_matches();
    }
}

uint64_t ansekai_join(ansekai_client *client, const char *room_id, int binary, ansekai_room_callback callback, void *user)
{
    if (!client || !client->client || !room_id)
    {
        return 0;
    }

    try
    {
        return client->client->join(room_id, binary != 0, [callback, user](uint64_t room, ansekai::RoomEvent type, const std::string &data, const std::string &error) {
            if (!callback)
            {
                return;
            }

            ansekai_room_event event{room, static_cast<int>(type), data.c_str(), error.empty() ? nullptr : error.c_str()};

            callback(user, &event);
        });
    }
    catch (...)
    {
        return 0;
    }
}

uint64_t ansekai_room_send(ansekai_client *client, uint64_t room, const char *message, ansekai_callback callback, void *user)
{
    auto value = parsed(message);

    if (!client || !client->client || !value)
    {
        return 0;
    }

    try
    {
        return client->client->room_send(room, std::move(*value), adapt(callback, user));
    }
    catch (...)
    {
        return 0;
    }
}

int ansekai_room_input(ansekai_client *client, uint64_t room, const char *message)
{
    auto value = parsed(message);

    if (!client || !client->client || !value)
    {
        return 0;
    }

    try
    {
        auto target = client->client->room(room);

        return target && target->input(*value) ? 1 : 0;
    }
    catch (...)
    {
        return 0;
    }
}

void ansekai_room_leave(ansekai_client *client, uint64_t room)
{
    if (client && client->client)
    {
        try
        {
            client->client->leave(room);
        }
        catch (...)
        {
        }
    }
}

const char *ansekai_room_protocol(ansekai_client *client, uint64_t room)
{
    try
    {
        auto target = client && client->client ? client->client->room(room) : nullptr;

        if (!target)
        {
            return nullptr;
        }

        // A static text, the game may keep it
        std::string protocol = target->protocol();

        return protocol == "tcp" ? "tcp" : protocol == "udp" ? "udp" : protocol == "webtransport" ? "webtransport" : "websocket";
    }
    catch (...)
    {
        return nullptr;
    }
}

double ansekai_room_time(ansekai_client *client, uint64_t room)
{
    auto target = client && client->client ? client->client->room(room) : nullptr;

    return target ? target->server_time() : 0.0;
}

double ansekai_room_ping(ansekai_client *client, uint64_t room)
{
    auto target = client && client->client ? client->client->room(room) : nullptr;

    return target ? target->ping() : -1.0;
}

size_t ansekai_room_state(ansekai_client *client, uint64_t room, char *buffer, size_t size)
{
    try
    {
        auto target = client && client->client ? client->client->room(room) : nullptr;

        return target ? copy_out(target->state_json(), buffer, size) : 0;
    }
    catch (...)
    {
        return 0;
    }
}

size_t ansekai_player(ansekai_client *client, char *buffer, size_t size)
{
    if (!client || !client->client)
    {
        return 0;
    }

    try
    {
        std::string player = client->client->player();

        if (player.empty() || player == "null")
        {
            return 0;
        }

        if (buffer && size > 0)
        {
            std::size_t copied = std::min(size - 1, player.size());

            std::memcpy(buffer, player.data(), copied);
            buffer[copied] = '\0';
        }

        return player.size() + 1;
    }
    catch (...)
    {
        return 0;
    }
}
