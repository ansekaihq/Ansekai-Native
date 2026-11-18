/*
 * Files of storage through the C API, the end to end tests run it.
 *
 * ansekai_files <url> <game key> <email> <password> <ca pem file or -> <folder> [protocol]
 *
 * With a protocol, websocket or webtransport, the storage module of the game asks for it and every file goes there.
 * It uploads a file of the disk and bytes of memory, reads them back whole and in part, replaces one, stops an upload halfway
 * and asks for a file that isn't there. The folder holds the files it writes.
 * It prints "ok" and returns 0, or prints the step that failed and returns 1.
 */
#include <ansekai/ansekai.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#define pause_ms(ms) Sleep(ms)
#else
#include <time.h>
static void pause_ms(int ms)
{
    struct timespec time = {ms / 1000, (long)(ms % 1000) * 1000000L};

    nanosleep(&time, NULL);
}
#endif

typedef struct answer
{
    int done;
    int status;
    char error[64];
    char *body;
    size_t size;
} answer;

static ansekai_client *client;

static void heard(void *user, const ansekai_result *result)
{
    answer *out = (answer *)user;

    out->done = 1;
    out->status = result->status;
    snprintf(out->error, sizeof(out->error), "%s", result->error ? result->error : "");
    free(out->body);
    out->size = result->body_size;
    out->body = (char *)malloc(result->body_size + 1);
    memcpy(out->body, result->body, result->body_size);
    out->body[result->body_size] = '\0';
}

/* Wait for a call that started, the most the transfer reported on its way is kept */
static int wait_for(uint64_t request, answer *out, uint64_t *seen_done, uint64_t *seen_total)
{
    if (!request)
    {
        return 0;
    }

    for (int waited = 0; waited < 60000 && !out->done; waited += 2)
    {
        uint64_t done = 0;
        uint64_t total = 0;

        if (seen_done && ansekai_transfer_progress(client, request, &done, &total))
        {
            *seen_done = done > *seen_done ? done : *seen_done;
            *seen_total = total;
        }

        ansekai_poll(client);
        pause_ms(2);
    }

    return out->done && out->error[0] == '\0';
}

static void reset(answer *out)
{
    free(out->body);
    memset(out, 0, sizeof(*out));
}

static int failed(const char *step, const char *detail)
{
    printf("FAILED %s: %s\n", step, detail ? detail : "");
    return 1;
}

static char *read_file(const char *path, size_t *size)
{
    FILE *file = fopen(path, "rb");

    if (!file)
    {
        return NULL;
    }

    fseek(file, 0, SEEK_END);

    long length = ftell(file);
    char *bytes = (char *)malloc((size_t)length + 1);

    fseek(file, 0, SEEK_SET);
    *size = fread(bytes, 1, (size_t)length, file);
    bytes[*size] = '\0';
    fclose(file);
    return bytes;
}

/* A text field of the answer, like the id inside {"file":{"id":"..."}} */
static void field_of(const char *body, const char *name, char *out, size_t size)
{
    char key[32];

    snprintf(key, sizeof(key), "\"%s\":\"", name);

    const char *at = strstr(body, key);

    out[0] = '\0';

    if (at)
    {
        at += strlen(key);
        snprintf(out, size, "%.*s", (int)(strchr(at, '"') - at), at);
    }
}

static void id_of(const char *body, char *id, size_t size)
{
    field_of(body, "id", id, size);
}

static int write_file(const char *path, const char *bytes, size_t size)
{
    FILE *file = fopen(path, "wb");

    if (!file)
    {
        return 0;
    }

    int ok = fwrite(bytes, 1, size, file) == size;

    return fclose(file) == 0 && ok;
}

int main(int argc, char **argv)
{
    if (argc < 7)
    {
        printf("usage: ansekai_files <url> <game key> <email> <password> <ca pem file or -> <folder>\n");
        return 2;
    }

    size_t ca_size = 0;
    char *ca = strcmp(argv[5], "-") != 0 ? read_file(argv[5], &ca_size) : NULL;
    ansekai_options options;
    answer out = {0};
    char path[1024];
    char back[1024];
    char id[64];
    char level[64];
    char etag[96];
    char text[256];

    ansekai_options_init(&options);
    options.url = argv[1];
    options.game_key = argv[2];
    options.ca_pem = ca;
    options.timeout_ms = 10000;
    options.threads = 1; /* Calls wait in one line, so a stopped upload is surely still waiting when it is stopped */
    client = ansekai_create(&options);

    if (!client)
    {
        return failed("create", NULL);
    }

    /* Nobody is signed in, an upload says so */
    if (wait_for(ansekai_upload(client, "x", 1, NULL, heard, &out), &out, NULL, NULL) || strcmp(out.error, "not_signed_in") != 0)
    {
        return failed("an upload without a player", out.error);
    }

    reset(&out);
    snprintf(text, sizeof(text), "{\"email\":\"%s\",\"password\":\"%s\"}", argv[3], argv[4]);

    if (!wait_for(ansekai_call(client, "auth.register", text, heard, &out), &out, NULL, NULL))
    {
        return failed("register", out.error);
    }

    /* A call of storage hears where the module wants to be, the files go on that road from then on */
    const char *wanted = argc > 7 ? argv[7] : "http";

    for (int round = 0; round < 50 && strcmp(ansekai_protocol(client, "storage"), wanted) != 0; round++)
    {
        reset(&out);
        wait_for(ansekai_call(client, "storage.list", "{}", heard, &out), &out, NULL, NULL);
        pause_ms(100);
    }

    if (strcmp(ansekai_protocol(client, "storage"), wanted) != 0)
    {
        return failed("storage moved", ansekai_protocol(client, "storage"));
    }

    /* Three megabytes of the disk, they go a piece at a time and the progress follows them */
    const size_t big = 3 * 1024 * 1024 + 17;
    char *bytes = (char *)malloc(big);
    uint32_t seed = 7;

    for (size_t index = 0; index < big; index++)
    {
        seed = seed * 1103515245u + 12345u;
        bytes[index] = (char)(seed >> 16);
    }

    snprintf(path, sizeof(path), "%s/level.bin", argv[6]);

    FILE *file = fopen(path, "wb");

    fwrite(bytes, 1, big, file);
    fclose(file);

    uint64_t done = 0;
    uint64_t total = 0;

    reset(&out);

    if (!wait_for(ansekai_upload_file(client, path, "{\"folder\":\"levels\"}", heard, &out), &out, &done, &total))
    {
        return failed("upload a file", out.error);
    }

    if (!strstr(out.body, "\"name\":\"level.bin\"") || !strstr(out.body, "\"folder\":\"levels\"") || !strstr(out.body, "\"size\":3145745"))
    {
        return failed("the uploaded file", out.body);
    }

    if (done == 0 || total != big)
    {
        snprintf(text, sizeof(text), "done %llu of %llu", (unsigned long long)done, (unsigned long long)total);
        return failed("progress of the upload", text);
    }

    id_of(out.body, id, sizeof(id));
    snprintf(level, sizeof(level), "%s", id);
    field_of(out.body, "etag", etag, sizeof(etag));

    /* Back to the disk, the same bytes, and nothing left beside them */
    snprintf(back, sizeof(back), "%s/level.copy", argv[6]);
    done = total = 0;
    reset(&out);

    if (!wait_for(ansekai_download_file(client, id, back, heard, &out), &out, &done, &total))
    {
        return failed("download a file", out.error);
    }

    size_t size = 0;
    char *copy = read_file(back, &size);

    if (!copy || size != big || memcmp(copy, bytes, big) != 0 || !strstr(out.body, "\"size\":3145745"))
    {
        return failed("the downloaded file", out.body);
    }

    snprintf(text, sizeof(text), "%s.part", back);

    if (fopen(text, "rb") || total != big)
    {
        return failed("a finished download", "its part file stayed or its size wasn't known");
    }

    free(copy);

    /* Bytes of memory, read back whole and in part */
    reset(&out);

    if (!wait_for(ansekai_upload(client, "hello\0world", 11, "{\"name\":\"note.bin\",\"access\":\"players\"}", heard, &out), &out, NULL, NULL) ||
        !strstr(out.body, "\"access\":\"players\""))
    {
        return failed("upload bytes", out.error[0] ? out.error : out.body);
    }

    id_of(out.body, id, sizeof(id));
    reset(&out);

    if (!wait_for(ansekai_download(client, id, 0, 0, heard, &out), &out, NULL, NULL) || out.size != 11 || memcmp(out.body, "hello\0world", 11) != 0)
    {
        return failed("download bytes", out.error);
    }

    reset(&out);

    if (!wait_for(ansekai_download(client, id, 1, 3, heard, &out), &out, NULL, NULL) || out.size != 3 || memcmp(out.body, "ell", 3) != 0 || out.status != 206)
    {
        return failed("download a part", out.error);
    }

    /* New bytes under the same id */
    snprintf(text, sizeof(text), "{\"id\":\"%s\"}", id);
    reset(&out);

    if (!wait_for(ansekai_upload(client, "bye!", 4, text, heard, &out), &out, NULL, NULL) || !strstr(out.body, id))
    {
        return failed("replace a file", out.error[0] ? out.error : out.body);
    }

    reset(&out);

    if (!wait_for(ansekai_download(client, id, 0, 0, heard, &out), &out, NULL, NULL) || out.size != 4 || memcmp(out.body, "bye!", 4) != 0)
    {
        return failed("the replaced bytes", out.error);
    }

    /* The game stops an upload that waits behind another one, it ends with aborted and the one in front goes on */
    answer first = {0};

    reset(&out);

    uint64_t front = ansekai_upload_file(client, path, "{\"name\":\"front.bin\"}", heard, &first);
    uint64_t stopped = ansekai_upload_file(client, path, "{\"name\":\"stopped.bin\"}", heard, &out);

    ansekai_cancel_transfer(client, stopped);

    if (wait_for(stopped, &out, NULL, NULL) || strcmp(out.error, "aborted") != 0)
    {
        return failed("stop an upload", out.error);
    }

    if (!wait_for(front, &first, NULL, NULL))
    {
        return failed("the upload in front of a stopped one", first.error);
    }

    reset(&first);

    /* A call that waits in line behind an upload never goes out when the game stops it */
    answer queued = {0};

    reset(&first);
    reset(&out);

    front = ansekai_upload_file(client, path, "{\"name\":\"front2.bin\"}", heard, &first);

    uint64_t call = ansekai_call(client, "data.set", "{\"key\":\"cancelled\",\"value\":1}", heard, &queued);

    ansekai_cancel(client, call);

    if (wait_for(call, &queued, NULL, NULL) || strcmp(queued.error, "aborted") != 0 || !wait_for(front, &first, NULL, NULL))
    {
        return failed("stop a call in line", queued.error);
    }

    reset(&out);

    wait_for(ansekai_call(client, "data.get", "{\"key\":\"cancelled\"}", heard, &out), &out, NULL, NULL);

    if (strcmp(out.error, "key_not_found") != 0)
    {
        return failed("a stopped call stays home", out.body);
    }

    reset(&queued);
    reset(&first);

    /* A download the network broke goes on where it stopped: the part of a megabyte and its etag lie next to the path */
    snprintf(back, sizeof(back), "%s/resume.bin", argv[6]);
    snprintf(text, sizeof(text), "%s.part", back);

    char tag[1100];

    snprintf(tag, sizeof(tag), "%s.part.etag", back);

    if (!write_file(text, bytes, 1024 * 1024) || !write_file(tag, etag, strlen(etag)))
    {
        return failed("a part to resume", text);
    }

    done = total = 0;
    reset(&out);

    if (!wait_for(ansekai_download_file(client, level, back, heard, &out), &out, &done, &total))
    {
        return failed("resume a download", out.error);
    }

    copy = read_file(back, &size);

    if (!copy || size != big || memcmp(copy, bytes, big) != 0 || fopen(text, "rb") || fopen(tag, "rb"))
    {
        return failed("the resumed file", out.body);
    }

    free(copy);

    /* A part of another version of the file starts again, its bytes would be wrong */
    remove(back);

    if (!write_file(text, "something else entirely", 23) || !write_file(tag, "an old etag", 11))
    {
        return failed("a part of another version", text);
    }

    reset(&out);

    if (!wait_for(ansekai_download_file(client, level, back, heard, &out), &out, NULL, NULL))
    {
        return failed("download over an old part", out.error);
    }

    copy = read_file(back, &size);

    if (!copy || size != big || memcmp(copy, bytes, big) != 0)
    {
        return failed("a new version starts again", out.body);
    }

    free(copy);

    /* A file that isn't there: its error, and no file at the path */
    snprintf(back, sizeof(back), "%s/missing.bin", argv[6]);
    reset(&out);

    if (wait_for(ansekai_download_file(client, "00000000-0000-0000-0000-000000000000", back, heard, &out), &out, NULL, NULL) || strcmp(out.error, "file_not_found") != 0)
    {
        return failed("a file that isn't there", out.error);
    }

    snprintf(text, sizeof(text), "%s.part", back);

    if (fopen(back, "rb") || fopen(text, "rb"))
    {
        return failed("a failed download", "it left a file");
    }

    /* The rest of storage goes through the calls, the stopped upload saved nothing */
    reset(&out);

    if (!wait_for(ansekai_call(client, "storage.list", "{}", heard, &out), &out, NULL, NULL) || !strstr(out.body, "level.bin") || !strstr(out.body, "note.bin") ||
        !strstr(out.body, "front.bin") || strstr(out.body, "stopped.bin"))
    {
        return failed("storage.list", out.error[0] ? out.error : out.body);
    }

    if (strcmp(ansekai_protocol(client, "storage"), wanted) != 0)
    {
        return failed("storage stayed", ansekai_protocol(client, "storage"));
    }

    reset(&out);
    free(bytes);
    free(ca);
    ansekai_destroy(client);
    printf("ok\n");
    return 0;
}
