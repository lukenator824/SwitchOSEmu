#include "content.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static bool is_nca(const char *name) {
    size_t length = strlen(name);
    return length > 4 && strcmp(name + length - 4, ".nca") == 0;
}

static char *field_value(char *line, const char *name) {
    size_t length = strlen(name);
    if (strncmp(line, name, length) != 0 || line[length] != ':') return NULL;
    char *value = line + length + 1;
    while (isspace((unsigned char)*value)) value++;
    value[strcspn(value, "\r\n")] = '\0';
    return value;
}

static int inspect_nca(const char *path, const char *key_path, const char *hactool_path,
                       ContentEntry *entry) {
    int output[2];
    if (pipe(output) != 0) return -1;
    pid_t child = fork();
    if (child < 0) {
        close(output[0]);
        close(output[1]);
        return -1;
    }
    if (child == 0) {
        close(output[0]);
        if (dup2(output[1], STDOUT_FILENO) < 0) _exit(127);
        close(output[1]);
        int null_fd = open("/dev/null", O_WRONLY);
        if (null_fd >= 0) {
            dup2(null_fd, STDERR_FILENO);
            close(null_fd);
        }
        execlp(hactool_path, hactool_path, "--disablekeywarns", "--suppresskeys",
               "-k", key_path, "-t", "nca", "-i", path, (char *)NULL);
        _exit(127);
    }

    close(output[1]);
    FILE *stream = fdopen(output[0], "r");
    bool has_title = false;
    bool has_type = false;
    bool has_key_area = false;
    if (stream) {
        char line[2048];
        while (fgets(line, sizeof(line), stream)) {
            char *value = field_value(line, "Title ID");
            if (value && !has_title) {
                char *end;
                errno = 0;
                unsigned long long id = strtoull(value, &end, 16);
                if (!errno && end != value && *end == '\0') {
                    entry->title_id = (u64)id;
                    has_title = true;
                }
            }
            value = field_value(line, "Content Type");
            if (value && !has_type && strlen(value) < sizeof(entry->type)) {
                strcpy(entry->type, value);
                has_type = true;
            }
            value = field_value(line, "Key Area Encryption Key");
            if (value && !has_key_area) {
                char *end;
                errno = 0;
                unsigned long area = strtoul(value, &end, 0);
                if (!errno && end != value && *end == '\0' && area <= 255) {
                    entry->key_area = (unsigned)area;
                    has_key_area = true;
                }
            }
        }
        fclose(stream);
    } else {
        close(output[0]);
    }
    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return stream && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
           has_title && has_type && has_key_area ? 0 : -1;
}

void content_index_free(ContentIndex *index) {
    for (size_t i = 0; i < index->count; i++) free(index->entries[i].path);
    free(index->entries);
    index->entries = NULL;
    index->count = 0;
}

int content_index_load(ContentIndex *index, const char *directory, const char *key_path,
                       const char *hactool_path) {
    DIR *dir = opendir(directory);
    if (!dir) return -1;
    ContentIndex loaded = {0};
    struct dirent *file;
    int result = 0;
    while ((file = readdir(dir)) != NULL) {
        if (!is_nca(file->d_name)) continue;
        size_t length = strlen(directory) + strlen(file->d_name) + 2;
        char *path = malloc(length);
        if (!path) { result = -1; break; }
        snprintf(path, length, "%s/%s", directory, file->d_name);
        ContentEntry entry = { .path = path };
        if (inspect_nca(path, key_path, hactool_path, &entry) != 0) {
            fprintf(stderr, "[CONTENT] Could not inspect %s\n", path);
            free(path);
            result = -1;
            break;
        }
        ContentEntry *entries = realloc(loaded.entries, (loaded.count + 1) * sizeof(*entries));
        if (!entries) {
            free(path);
            result = -1;
            break;
        }
        loaded.entries = entries;
        loaded.entries[loaded.count++] = entry;
    }
    closedir(dir);
    if (result != 0) {
        content_index_free(&loaded);
        return -1;
    }
    content_index_free(index);
    *index = loaded;
    return 0;
}

const ContentEntry *content_find(const ContentIndex *index, u64 title_id, const char *type) {
    const ContentEntry *match = NULL;
    for (size_t i = 0; i < index->count; i++) {
        const ContentEntry *entry = &index->entries[i];
        if (entry->title_id == title_id && strcmp(entry->type, type) == 0) {
            if (match) return NULL;
            match = entry;
        }
    }
    return match;
}
