#include "ansekai/ansekai.h"

#include "client.hpp"
#include "fields.hpp"
#include "timeline.hpp"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>

/**
 * Usings
 */
using ansekai::Client;
using ansekai::Result;
using ansekai::Session;
using json = nlohmann::json;

struct ansekai_client
{
    std::shared_ptr<Client> client;
};

namespace
{
    // A field of the options is read only when the game that filled them knew about it
    template <typename Field>
    bool has(const ansekai_sync_options *options, const Field *field)
    {
        auto end = reinterpret_cast<const char *>(field) - reinterpret_cast<const char *>(options) + sizeof(Field);

        return options->size >= static_cast<std::size_t>(end);
    }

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
            answer.body_size = result.body.size();
            callback(user, &answer);
        };
    }

    // Nothing C++ throws crosses into the game, a call that fails inside gives what it gives for a client that is gone
    template <typename Value, typename Work>
    Value guarded(Value otherwise, Work work)
    {
        try
        {
            return work();
        }
        catch (...)
        {
            return otherwise;
        }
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
    return ANSEKAI_SDK_VERSION;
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

        if (has(options, &options->sdk) && options->sdk && *options->sdk)
        {
            settings.sdk = options->sdk;
        }

        auto client = std::make_shared<Client>(std::move(settings));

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
    if (client)
    {
        client->client->close();
        delete client;
    }
}

int ansekai_poll(ansekai_client *client)
{
    if (!client || !client->client)
    {
        return 0;
    }

    // A callback may destroy the client it came from, it ends when this lets go of it
    std::shared_ptr<Client> running = client->client;

    try
    {
        return running->poll();
    }
    catch (...)
    {
        return 0;
    }
}

uint64_t ansekai_call(ansekai_client *client, const char *method, const char *params, ansekai_callback callback, void *user)
{
    return guarded<uint64_t>(0, [&]() -> uint64_t {
        json body = params ? ansekai::read_json(params) : json::object();

        if (!method || !body.is_object())
        {
            return 0;
        }

        std::string name = method;

        // The calls of auth change the session, they take the same road as their own functions
        Session session = name == "auth.register" || name == "auth.login" || name == "auth.guest" || name == "auth.google" ? Session::Start
                          : name == "auth.upgrade" || name == "auth.confirm"                                              ? Session::Upgrade
                          : name == "auth.logout"                                                                         ? Session::End
                          : name == "auth.me"                                                                             ? Session::Me
                                                                                                                          : Session::None;

        return start(client, method, std::move(body), session, callback, user);
    });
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

uint64_t ansekai_google(ansekai_client *client, const char *id_token, ansekai_callback callback, void *user)
{
    return start(client, "auth.google", json{{"idToken", id_token ? id_token : ""}}, Session::Start, callback, user);
}

uint64_t ansekai_upgrade_google(ansekai_client *client, const char *id_token, ansekai_callback callback, void *user)
{
    return start(client, "auth.upgrade", json{{"idToken", id_token ? id_token : ""}}, Session::Upgrade, callback, user);
}

uint64_t ansekai_forgot_password(ansekai_client *client, const char *email, const char *language, ansekai_callback callback, void *user)
{
    return start(client, "auth.forgot", json{{"email", email ? email : ""}, {"locale", language ? language : ""}}, Session::None, callback, user);
}

uint64_t ansekai_reset_password(ansekai_client *client, const char *ticket, const char *code, const char *password, ansekai_callback callback, void *user)
{
    return start(client, "auth.reset", json{{"ticket", ticket ? ticket : ""}, {"code", code ? code : ""}, {"password", password ? password : ""}}, Session::None, callback, user);
}

uint64_t ansekai_verify_email(ansekai_client *client, const char *language, ansekai_callback callback, void *user)
{
    return start(client, "auth.verify", json{{"locale", language ? language : ""}}, Session::None, callback, user);
}

uint64_t ansekai_change_email(ansekai_client *client, const char *email, const char *password, const char *language, ansekai_callback callback, void *user)
{
    json body = account(email, password);

    body["locale"] = language ? language : "";

    return start(client, "auth.email", std::move(body), Session::None, callback, user);
}

uint64_t ansekai_confirm_email(ansekai_client *client, const char *ticket, const char *code, const char *current_code, ansekai_callback callback, void *user)
{
    // The player of the session changes and the session goes on, like after an upgrade
    return start(client, "auth.confirm", json{{"ticket", ticket ? ticket : ""}, {"code", code ? code : ""}, {"currentCode", current_code ? current_code : ""}}, Session::Upgrade, callback, user);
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
        return guarded<std::optional<json>>(std::nullopt, [&] {
            json value = ansekai::read_json(text ? text : "null");

            return value.is_discarded() ? std::nullopt : std::optional<json>(std::move(value));
        });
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

uint64_t ansekai_content(ansekai_client *client, const char *language, ansekai_callback callback, void *user)
{
    if (!client || !client->client)
    {
        return 0;
    }

    try
    {
        return client->client->content(text(language), adapt(callback, user));
    }
    catch (...)
    {
        return 0;
    }
}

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

void ansekai_sync_options_init(ansekai_sync_options *options)
{
    if (!options)
    {
        return;
    }

    std::memset(options, 0, sizeof(*options));
    options->size = sizeof(*options);
    options->shape = ANSEKAI_SHAPE_CAPSULE;
    options->radius = 0.4f;
    options->height = 1;
    options->box[0] = options->box[1] = options->box[2] = 1;
    options->step = 0.3f;
    options->skin = 0.08f;
    options->rotation[3] = 1;
}

uint64_t ansekai_sync_spawn(ansekai_client *client, uint64_t room, const ansekai_sync_options *options, ansekai_callback callback, void *user)
{
    return guarded<uint64_t>(0, [&]() -> uint64_t {
        if (!client || !client->client || !options || !has(options, &options->rotation))
        {
            return 0;
        }

        const char *kinds[] = {"capsule", "sphere", "box"};
        json spawn = {{"shape", {{"kind", kinds[options->shape >= 0 && options->shape <= 2 ? options->shape : 0]},
                                 {"radius", options->radius},
                                 {"height", options->height},
                                 {"size", {options->box[0], options->box[1], options->box[2]}},
                                 {"center", {options->center[0], options->center[1], options->center[2]}}}},
                      {"maxSpeed", options->max_speed},
                      {"step", options->step},
                      {"skin", options->skin},
                      {"position", {options->position[0], options->position[1], options->position[2]}},
                      {"rotation", {options->rotation[0], options->rotation[1], options->rotation[2], options->rotation[3]}}};

        if (options->prefab)
        {
            spawn["prefab"] = options->prefab;
        }

        if (options->data)
        {
            auto data = parsed(options->data);

            if (!data)
            {
                return 0;
            }

            spawn["data"] = std::move(*data);
        }

        return client->client->sync_spawn(room, std::move(spawn), adapt(callback, user));
    });
}

uint64_t ansekai_sync_despawn(ansekai_client *client, uint64_t room, uint32_t object, ansekai_callback callback, void *user)
{
    if (!client || !client->client)
    {
        return 0;
    }

    try
    {
        return client->client->sync_despawn(room, object, adapt(callback, user));
    }
    catch (...)
    {
        return 0;
    }
}

int ansekai_sync_move(ansekai_client *client, uint64_t room, uint32_t object, const float position[3], const float rotation[4], const float velocity[3])
{
    const float still[3] = {0, 0, 0};

    if (!client || !client->client || !position || !rotation)
    {
        return 0;
    }

    try
    {
        auto target = client->client->room(room);

        return target && target->move(object, position, rotation, velocity ? velocity : still) ? 1 : 0;
    }
    catch (...)
    {
        return 0;
    }
}

int ansekai_sync_sample(ansekai_client *client, uint64_t room, uint32_t object, double time, float position[3], float rotation[4], float velocity[3])
{
    float ignored[3];

    if (!client || !client->client || !position || !rotation)
    {
        return 0;
    }

    try
    {
        auto target = client->client->room(room);

        return target && target->sample(object, time, position, rotation, velocity ? velocity : ignored) ? 1 : 0;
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
    return guarded<double>(0, [&] {
        auto target = client && client->client ? client->client->room(room) : nullptr;

        return target ? target->server_time() : 0.0;
    });
}

double ansekai_room_render_time(ansekai_client *client, uint64_t room, double delay)
{
    return guarded<double>(0, [&] {
        auto target = client && client->client ? client->client->room(room) : nullptr;

        return target ? target->server_time() - (delay > 0 ? delay : 0.1) : 0.0;
    });
}

double ansekai_room_ping(ansekai_client *client, uint64_t room)
{
    return guarded<double>(-1, [&] {
        auto target = client && client->client ? client->client->room(room) : nullptr;

        return target ? target->ping() : -1.0;
    });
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

namespace
{
    // The options of a file, nothing when they aren't an object
    std::optional<json> file_options(const char *options)
    {
        json value = options ? ansekai::read_json(options) : json::object();

        return value.is_object() ? std::optional<json>(std::move(value)) : std::nullopt;
    }

    // A file of the disk read a piece at a time, it stays open as long as its upload
    std::shared_ptr<ansekai::http::Source> from_disk(const std::string &path)
    {
        std::error_code problem;
        auto size = std::filesystem::file_size(path, problem);
        std::shared_ptr<std::FILE> file(std::fopen(path.c_str(), "rb"), [](std::FILE *open) {
            if (open)
            {
                std::fclose(open);
            }
        });

        if (problem || !file)
        {
            return nullptr;
        }

        auto source = std::make_shared<ansekai::http::Source>();

        source->size = size;
        source->read = [file](char *data, std::size_t count) { return static_cast<long>(std::fread(data, 1, count, file.get())); };
        source->rewind = [file] { return std::fseek(file.get(), 0, SEEK_SET) == 0; };
        return source;
    }

    // The type a file most likely is by its ending, the server keeps it and gives it back with every download
    std::string type_of(const std::string &path)
    {
        static const std::pair<const char *, const char *> kTypes[] = {
            {".png", "image/png"},   {".jpg", "image/jpeg"},       {".jpeg", "image/jpeg"},        {".webp", "image/webp"},
            {".gif", "image/gif"},   {".json", "application/json"}, {".txt", "text/plain; charset=utf-8"}, {".ogg", "audio/ogg"},
            {".mp3", "audio/mpeg"},  {".wav", "audio/wav"},        {".mp4", "video/mp4"},
        };
        std::string ending = std::filesystem::path(path).extension().string();

        for (auto &letter : ending)
        {
            letter = static_cast<char>(std::tolower(static_cast<unsigned char>(letter)));
        }

        for (const auto &[known, type] : kTypes)
        {
            if (ending == known)
            {
                return type;
            }
        }

        return "application/octet-stream";
    }

    uint64_t send_file(ansekai_client *client, std::shared_ptr<ansekai::http::Source> source, json options, ansekai_callback callback, void *user)
    {
        if (!client || !client->client || !source)
        {
            return 0;
        }

        try
        {
            return client->client->upload(std::move(source), std::move(options), adapt(callback, user));
        }
        catch (...)
        {
            return 0;
        }
    }
} // namespace

uint64_t ansekai_upload(ansekai_client *client, const void *data, size_t size, const char *options, ansekai_callback callback, void *user)
{
    return guarded<uint64_t>(0, [&]() -> uint64_t {
        auto settings = file_options(options);

        if (!settings || (!data && size > 0))
        {
            return 0;
        }

        auto bytes = std::make_shared<std::string>(static_cast<const char *>(data), size);
        auto offset = std::make_shared<std::size_t>(0);
        auto source = std::make_shared<ansekai::http::Source>();

        source->size = size;
        source->read = [bytes, offset](char *into, std::size_t count) {
            count = std::min(count, bytes->size() - *offset);
            std::memcpy(into, bytes->data() + *offset, count);
            *offset += count;
            return static_cast<long>(count);
        };
        source->rewind = [offset] {
            *offset = 0;
            return true;
        };

        return send_file(client, std::move(source), std::move(*settings), callback, user);
    });
}

uint64_t ansekai_upload_file(ansekai_client *client, const char *path, const char *options, ansekai_callback callback, void *user)
{
    return guarded<uint64_t>(0, [&]() -> uint64_t {
        auto settings = file_options(options);

        if (!settings || !path)
        {
            return 0;
        }

        if (!settings->contains("name") && !settings->contains("id"))
        {
            (*settings)["name"] = std::filesystem::path(path).filename().string();
        }

        if (!settings->contains("contentType"))
        {
            (*settings)["contentType"] = type_of(path);
        }

        return send_file(client, from_disk(path), std::move(*settings), callback, user);
    });
}

uint64_t ansekai_download(ansekai_client *client, const char *file_id, uint64_t offset, uint64_t length, ansekai_callback callback, void *user)
{
    if (!client || !client->client || !file_id)
    {
        return 0;
    }

    try
    {
        return client->client->download(file_id, offset, length, "", adapt(callback, user));
    }
    catch (...)
    {
        return 0;
    }
}

uint64_t ansekai_download_file(ansekai_client *client, const char *file_id, const char *path, ansekai_callback callback, void *user)
{
    if (!client || !client->client || !file_id || !path || !*path)
    {
        return 0;
    }

    try
    {
        return client->client->download(file_id, 0, 0, path, adapt(callback, user));
    }
    catch (...)
    {
        return 0;
    }
}

int ansekai_transfer_progress(ansekai_client *client, uint64_t request, uint64_t *done, uint64_t *total)
{
    return guarded<int>(0, [&]() -> int {
        uint64_t moved = 0;
        uint64_t whole = 0;
        bool running = client && client->client && client->client->progress(request, moved, whole);

        if (done)
        {
            *done = moved;
        }

        if (total)
        {
            *total = whole;
        }

        return running ? 1 : 0;
    });
}

void ansekai_cancel_transfer(ansekai_client *client, uint64_t request)
{
    if (client && client->client)
    {
        try
        {
            client->client->cancel(request);
        }
        catch (...)
        {
        }
    }
}

struct ansekai_timeline
{
    ansekai::Timeline timeline;
};

ansekai_timeline *ansekai_timeline_create(size_t count, double kept_seconds)
{
    if (count == 0)
    {
        return nullptr;
    }

    try
    {
        return new ansekai_timeline{ansekai::Timeline(count, kept_seconds)};
    }
    catch (...)
    {
        return nullptr;
    }
}

void ansekai_timeline_destroy(ansekai_timeline *timeline)
{
    delete timeline;
}

void ansekai_timeline_push(ansekai_timeline *timeline, double time, const double *values)
{
    if (timeline && values)
    {
        try
        {
            timeline->timeline.push(time, values);
        }
        catch (...)
        {
        }
    }
}

int ansekai_timeline_sample(const ansekai_timeline *timeline, double time, uint32_t angles, double *out)
{
    return timeline && out && timeline->timeline.sample(time, angles, out) ? 1 : 0;
}

void ansekai_timeline_clear(ansekai_timeline *timeline)
{
    if (timeline)
    {
        timeline->timeline.clear();
    }
}

void ansekai_cancel(ansekai_client *client, uint64_t request)
{
    if (client && client->client)
    {
        try
        {
            client->client->cancel(request);
        }
        catch (...)
        {
        }
    }
}

void ansekai_on_assigned(ansekai_client *client, ansekai_assigned_callback callback, void *user)
{
    if (!client || !client->client)
    {
        return;
    }

    try
    {
        if (!callback)
        {
            client->client->on_assigned(nullptr);
            return;
        }

        client->client->on_assigned([callback, user](const std::string &room) { callback(user, room.c_str()); });
    }
    catch (...)
    {
    }
}
