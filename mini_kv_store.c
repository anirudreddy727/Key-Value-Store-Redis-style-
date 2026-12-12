#define _CRT_SECURE_NO_WARNINGS
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define INITIAL_BUCKETS 16u
#define DEFAULT_FILE "kv_store.db"
#define FILE_HEADER "KVSTORE1"

typedef struct Entry {
    char *key;
    char *value;
    int64_t expires_at; /* Unix time; 0 means no expiration. */
    struct Entry *next;
} Entry;

typedef struct {
    Entry **buckets;
    size_t bucket_count;
    size_t size;
} Store;

static char *copy_string(const char *s) {
    size_t n = strlen(s) + 1;
    char *copy = (char *)malloc(n);
    if (copy != NULL) memcpy(copy, s, n);
    return copy;
}

static uint64_t hash_key(const char *key) {
    uint64_t h = UINT64_C(14695981039346656037);
    while (*key != '\0') {
        h ^= (unsigned char)*key++;
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static int store_init(Store *store) {
    store->buckets = (Entry **)calloc(INITIAL_BUCKETS, sizeof(Entry *));
    if (store->buckets == NULL) return 0;
    store->bucket_count = INITIAL_BUCKETS;
    store->size = 0;
    return 1;
}

static void store_clear(Store *store) {
    size_t i;
    if (store->buckets == NULL) return;
    for (i = 0; i < store->bucket_count; ++i) {
        Entry *entry = store->buckets[i];
        while (entry != NULL) {
            Entry *next = entry->next;
            free(entry->key);
            free(entry->value);
            free(entry);
            entry = next;
        }
    }
    free(store->buckets);
    store->buckets = NULL;
    store->bucket_count = 0;
    store->size = 0;
}

static Entry *find_raw(Store *store, const char *key) {
    size_t index;
    Entry *entry;
    if (store->bucket_count == 0) return NULL;
    index = (size_t)(hash_key(key) % store->bucket_count);
    for (entry = store->buckets[index]; entry != NULL; entry = entry->next) {
        if (strcmp(entry->key, key) == 0) return entry;
    }
    return NULL;
}

static int resize_store(Store *store, size_t new_count) {
    Entry **new_buckets = (Entry **)calloc(new_count, sizeof(Entry *));
    size_t i;
    if (new_buckets == NULL) return 0;
    for (i = 0; i < store->bucket_count; ++i) {
        Entry *entry = store->buckets[i];
        while (entry != NULL) {
            Entry *next = entry->next;
            size_t index = (size_t)(hash_key(entry->key) % new_count);
            entry->next = new_buckets[index];
            new_buckets[index] = entry;
            entry = next;
        }
    }
    free(store->buckets);
    store->buckets = new_buckets;
    store->bucket_count = new_count;
    return 1;
}

static int store_set(Store *store, const char *key, const char *value) {
    Entry *entry = find_raw(store, key);
    char *new_value = copy_string(value);
    if (new_value == NULL) return 0;
    if (entry != NULL) {
        free(entry->value);
        entry->value = new_value;
        entry->expires_at = 0; /* SET clears any previous expiration. */
        return 1;
    }
    if (store->size >= store->bucket_count - store->bucket_count / 4 &&
        store->bucket_count <= SIZE_MAX / 2) {
        (void)resize_store(store, store->bucket_count * 2);
    }
    entry = (Entry *)malloc(sizeof(Entry));
    if (entry == NULL) {
        free(new_value);
        return 0;
    }
    entry->key = copy_string(key);
    if (entry->key == NULL) {
        free(new_value);
        free(entry);
        return 0;
    }
    entry->value = new_value;
    entry->expires_at = 0;
    {
        size_t index = (size_t)(hash_key(key) % store->bucket_count);
        entry->next = store->buckets[index];
        store->buckets[index] = entry;
    }
    ++store->size;
    return 1;
}

static int store_delete(Store *store, const char *key) {
    size_t index;
    Entry **link;
    if (store->bucket_count == 0) return 0;
    index = (size_t)(hash_key(key) % store->bucket_count);
    link = &store->buckets[index];
    while (*link != NULL) {
        Entry *entry = *link;
        if (strcmp(entry->key, key) == 0) {
            *link = entry->next;
            free(entry->key);
            free(entry->value);
            free(entry);
            --store->size;
            return 1;
        }
        link = &entry->next;
    }
    return 0;
}

static int is_expired(const Entry *entry, int64_t now) {
    return entry->expires_at != 0 && now >= entry->expires_at;
}

static Entry *find_live(Store *store, const char *key) {
    Entry *entry = find_raw(store, key);
    if (entry != NULL && is_expired(entry, (int64_t)time(NULL))) {
        (void)store_delete(store, key);
        return NULL;
    }
    return entry;
}

static void purge_expired(Store *store) {
    size_t i;
    int64_t now = (int64_t)time(NULL);
    for (i = 0; i < store->bucket_count; ++i) {
        Entry **link = &store->buckets[i];
        while (*link != NULL) {
            Entry *entry = *link;
            if (is_expired(entry, now)) {
                *link = entry->next;
                free(entry->key);
                free(entry->value);
                free(entry);
                --store->size;
            } else {
                link = &entry->next;
            }
        }
    }
}

static int valid_key(const char *key) {
    const unsigned char *p = (const unsigned char *)key;
    if (*p == '\0') return 0;
    while (*p != '\0') {
        if (isspace(*p) || iscntrl(*p)) return 0;
        ++p;
    }
    return 1;
}

/* Dynamic, standard-C line reader used for both the prompt and save files. */
static char *read_line(FILE *input) {
    size_t length = 0, capacity = 128;
    char *line = (char *)malloc(capacity);
    int ch;
    if (line == NULL) return NULL;
    while ((ch = fgetc(input)) != EOF && ch != '\n') {
        if (length + 1 >= capacity) {
            size_t next_capacity;
            char *next;
            if (capacity > SIZE_MAX / 2) {
                free(line);
                return NULL;
            }
            next_capacity = capacity * 2;
            next = (char *)realloc(line, next_capacity);
            if (next == NULL) {
                free(line);
                return NULL;
            }
            line = next;
            capacity = next_capacity;
        }
        line[length++] = (char)ch;
    }
    if (ch == EOF && length == 0) {
        free(line);
        return NULL;
    }
    if (length > 0 && line[length - 1] == '\r') --length;
    line[length] = '\0';
    return line;
}

static void trim_right(char *s) {
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
}

static char *next_word(char **cursor) {
    char *start = *cursor;
    while (*start != '\0' && isspace((unsigned char)*start)) ++start;
    if (*start == '\0') {
        *cursor = start;
        return NULL;
    }
    {
        char *end = start;
        while (*end != '\0' && !isspace((unsigned char)*end)) ++end;
        if (*end != '\0') {
            *end++ = '\0';
        }
        *cursor = end;
    }
    return start;
}

static int parse_int64(const char *text, int64_t *result) {
    char *end;
    long long value;
    if (text == NULL || *text == '\0') return 0;
    errno = 0;
    value = strtoll(text, &end, 10);
    if (errno == ERANGE || *end != '\0') return 0;
    *result = (int64_t)value;
    return 1;
}

static int parse_nonnegative(const char *text, int64_t *result) {
    if (!parse_int64(text, result) || *result < 0) return 0;
    return 1;
}

static int write_hex(FILE *file, const char *text) {
    const unsigned char *p = (const unsigned char *)text;
    while (*p != '\0') {
        if (fprintf(file, "%02X", (unsigned int)*p) < 0) return 0;
        ++p;
    }
    return 1;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *decode_hex(const char *hex, size_t byte_count) {
    size_t i;
    char *text = (char *)malloc(byte_count + 1);
    if (text == NULL) return NULL;
    for (i = 0; i < byte_count; ++i) {
        int high = hex_digit(hex[i * 2]);
        int low = hex_digit(hex[i * 2 + 1]);
        if (high < 0 || low < 0) {
            free(text);
            return NULL;
        }
        text[i] = (char)((high << 4) | low);
    }
    text[byte_count] = '\0';
    if (memchr(text, '\0', byte_count) != NULL) {
        free(text);
        return NULL;
    }
    return text;
}

static int save_store(Store *store, const char *filename, uint64_t commands_used) {
    FILE *file;
    size_t i;
    int ok = 1;
    purge_expired(store);
    file = fopen(filename, "w");
    if (file == NULL) return 0;
    if (fprintf(file, "%s %" PRIu64 "\n", FILE_HEADER, commands_used) < 0) ok = 0;
    for (i = 0; ok && i < store->bucket_count; ++i) {
        Entry *entry;
        for (entry = store->buckets[i]; entry != NULL; entry = entry->next) {
            size_t key_length = strlen(entry->key);
            size_t value_length = strlen(entry->value);
            if (fprintf(file, "%zu %zu %" PRId64 " ", key_length, value_length,
                        entry->expires_at) < 0 ||
                !write_hex(file, entry->key) || fputc(' ', file) == EOF ||
                !write_hex(file, entry->value) || fputc('\n', file) == EOF) {
                ok = 0;
                break;
            }
        }
    }
    if (fclose(file) != 0) ok = 0;
    return ok;
}

/* Returns 1 on success, 0 if missing, and -1 if unreadable or malformed. */
static int load_store(Store *store, const char *filename,
                      uint64_t *saved_commands, size_t *loaded_keys) {
    FILE *file = fopen(filename, "r");
    Store loaded;
    char *line;
    uint64_t commands = 0;
    size_t count = 0;
    int valid = 1;
    if (file == NULL) return errno == ENOENT ? 0 : -1;
    if (!store_init(&loaded)) {
        fclose(file);
        return -1;
    }
    line = read_line(file);
    if (line == NULL) valid = 0;
    if (valid) {
        char extra;
        if (sscanf(line, FILE_HEADER " %" SCNu64 " %c", &commands, &extra) != 1) valid = 0;
    }
    free(line);
    while (valid && (line = read_line(file)) != NULL) {
        size_t key_length, value_length;
        int64_t expires_at;
        int offset = 0;
        size_t key_hex_length;
        const char *key_hex, *value_hex;
        char *key = NULL, *value = NULL;
        trim_right(line);
        if (sscanf(line, "%zu %zu %" SCNd64 " %n", &key_length, &value_length,
                   &expires_at, &offset) != 3 || offset <= 0 || key_length == 0 ||
            key_length > SIZE_MAX / 2 || value_length > SIZE_MAX / 2) {
            valid = 0;
            free(line);
            break;
        }
        key_hex_length = key_length * 2;
        key_hex = line + offset;
        if (strlen(key_hex) < key_hex_length + 1 || key_hex[key_hex_length] != ' ') {
            valid = 0;
            free(line);
            break;
        }
        value_hex = key_hex + key_hex_length + 1;
        if (strlen(value_hex) != value_length * 2) {
            valid = 0;
            free(line);
            break;
        }
        key = decode_hex(key_hex, key_length);
        value = decode_hex(value_hex, value_length);
        if (key == NULL || value == NULL || !valid_key(key)) {
            valid = 0;
            free(key);
            free(value);
            free(line);
            break;
        }
        if (expires_at == 0 || expires_at > (int64_t)time(NULL)) {
            if (!store_set(&loaded, key, value)) {
                valid = 0;
            } else {
                Entry *entry = find_raw(&loaded, key);
                entry->expires_at = expires_at;
                ++count;
            }
        }
        free(key);
        free(value);
        free(line);
    }
    if (ferror(file)) valid = 0;
    fclose(file);
    if (!valid) {
        store_clear(&loaded);
        return -1;
    }
    store_clear(store);
    *store = loaded;
    *saved_commands = commands;
    *loaded_keys = count;
    return 1;
}

static uint64_t saturating_add(uint64_t a, uint64_t b) {
    return UINT64_MAX - a < b ? UINT64_MAX : a + b;
}

static void print_help(void) {
    puts("Commands:");
    puts("  SET key value       Store text (the value may contain spaces)");
    puts("  GET key             Show a value");
    puts("  DEL key             Delete a key");
    puts("  EXISTS key          Check whether a key exists");
    puts("  KEYS                List all live keys");
    puts("  EXPIRE key seconds  Expire a key after the given number of seconds");
    puts("  INCR key            Increment an integer value, starting at 1");
    puts("  SAVE [file]         Save data (default file: " DEFAULT_FILE ")");
    puts("  LOAD [file]         Load data (default file: " DEFAULT_FILE ")");
    puts("  COUNT               Show non-empty command lines entered");
    puts("  HELP                Show this help");
    puts("  EXIT                Quit the program");
    puts("Keys cannot contain spaces. SET replaces a value and clears its expiry.");
    puts("SAVE files are loaded automatically at startup. File names cannot contain spaces.");
}

int main(void) {
    Store store;
    uint64_t commands_used = 0;
    uint64_t commands_this_run = 0;
    uint64_t saved_commands = 0;
    size_t loaded_keys = 0;
    int load_result;
    if (!store_init(&store)) {
        fputs("Error: could not allocate the key store.\n", stderr);
        return 1;
    }
    load_result = load_store(&store, DEFAULT_FILE, &saved_commands, &loaded_keys);
    if (load_result == 1) {
        commands_used = saved_commands;
        printf("Loaded %zu key(s) from %s.\n", loaded_keys, DEFAULT_FILE);
    } else if (load_result == 0) {
        printf("No save file found; starting with an empty store.\n");
    } else {
        printf("Could not load %s; starting with an empty store.\n", DEFAULT_FILE);
    }
    puts("Mini key-value store (hash table with chaining). Type HELP for commands.");

    for (;;) {
        char *line;
        char *cursor;
        char *command;
        printf("kv> ");
        fflush(stdout);
        line = read_line(stdin);
        if (line == NULL) break;
        trim_right(line);
        cursor = line;
        command = next_word(&cursor);
        if (command == NULL) {
            free(line);
            continue;
        }
        commands_used = saturating_add(commands_used, 1);
        commands_this_run = saturating_add(commands_this_run, 1);
        {
            char *p;
            for (p = command; *p != '\0'; ++p) *p = (char)toupper((unsigned char)*p);
        }

        if (strcmp(command, "SET") == 0) {
            char *key = next_word(&cursor);
            char *value = cursor;
            while (*value != '\0' && isspace((unsigned char)*value)) ++value;
            if (key == NULL || *value == '\0' || !valid_key(key)) {
                puts("Usage: SET key value (value may contain spaces)");
            } else if (store_set(&store, key, value)) {
                puts("OK");
            } else {
                puts("Error: not enough memory to store the value.");
            }
        } else if (strcmp(command, "GET") == 0 || strcmp(command, "DEL") == 0 ||
                   strcmp(command, "EXISTS") == 0 || strcmp(command, "INCR") == 0) {
            char *key = next_word(&cursor);
            char *extra = next_word(&cursor);
            if (key == NULL || extra != NULL || !valid_key(key)) {
                printf("Usage: %s key\n", command);
            } else if (strcmp(command, "GET") == 0) {
                Entry *entry = find_live(&store, key);
                if (entry == NULL) puts("(nil) key not found");
                else printf("%s\n", entry->value);
            } else if (strcmp(command, "DEL") == 0) {
                puts(store_delete(&store, key) ? "Deleted." : "(0) key not found");
            } else if (strcmp(command, "EXISTS") == 0) {
                puts(find_live(&store, key) != NULL ? "1 (exists)" : "0 (not found)");
            } else {
                Entry *entry = find_live(&store, key);
                long long number;
                char *end;
                char buffer[64];
                if (entry == NULL) {
                    strcpy(buffer, "1");
                    if (!store_set(&store, key, buffer)) puts("Error: not enough memory.");
                    else puts("1");
                } else {
                    errno = 0;
                    number = strtoll(entry->value, &end, 10);
                    if (errno == ERANGE || end == entry->value || *end != '\0') {
                        puts("Error: INCR requires an integer value.");
                    } else if (number == LLONG_MAX) {
                        puts("Error: integer is already at its maximum value.");
                    } else {
                        int64_t expiry = entry->expires_at;
                        (void)snprintf(buffer, sizeof(buffer), "%lld", number + 1);
                        {
                            char *new_value = copy_string(buffer);
                            if (new_value == NULL) puts("Error: not enough memory.");
                            else {
                                free(entry->value);
                                entry->value = new_value;
                                entry->expires_at = expiry;
                                puts(buffer);
                            }
                        }
                    }
                }
            }
        } else if (strcmp(command, "KEYS") == 0) {
            char *extra = next_word(&cursor);
            size_t i, shown = 0;
            if (extra != NULL) puts("Usage: KEYS");
            else {
                purge_expired(&store);
                for (i = 0; i < store.bucket_count; ++i) {
                    Entry *entry;
                    for (entry = store.buckets[i]; entry != NULL; entry = entry->next) {
                        puts(entry->key);
                        ++shown;
                    }
                }
                if (shown == 0) puts("(empty)");
            }
        } else if (strcmp(command, "EXPIRE") == 0) {
            char *key = next_word(&cursor);
            char *seconds_text = next_word(&cursor);
            char *extra = next_word(&cursor);
            int64_t seconds;
            if (key == NULL || seconds_text == NULL || extra != NULL || !valid_key(key) ||
                !parse_nonnegative(seconds_text, &seconds)) {
                puts("Usage: EXPIRE key seconds (seconds must be a non-negative integer)");
            } else {
                Entry *entry = find_live(&store, key);
                if (entry == NULL) puts("0 (key not found)");
                else if (seconds == 0) {
                    (void)store_delete(&store, key);
                    puts("Key expired immediately.");
                } else {
                    time_t now_time = time(NULL);
                    int64_t now = (int64_t)now_time;
                    if (now_time == (time_t)-1 || now < 0 || seconds > INT64_MAX - now) {
                        puts("Error: expiration time is outside the supported range.");
                    } else {
                        entry->expires_at = now + seconds;
                        puts("Expiration set.");
                    }
                }
            }
        } else if (strcmp(command, "SAVE") == 0 || strcmp(command, "LOAD") == 0) {
            char *filename = next_word(&cursor);
            char *extra = next_word(&cursor);
            const char *path = filename == NULL ? DEFAULT_FILE : filename;
            if (extra != NULL) {
                printf("Usage: %s [file]\n", command);
            } else if (strcmp(command, "SAVE") == 0) {
                if (save_store(&store, path, commands_used)) printf("Saved to %s.\n", path);
                else printf("Error: could not save to %s.\n", path);
            } else {
                size_t count = 0;
                uint64_t file_commands = 0;
                int result = load_store(&store, path, &file_commands, &count);
                if (result == 1) {
                    commands_used = saturating_add(file_commands, commands_this_run);
                    printf("Loaded %zu key(s) from %s.\n", count, path);
                } else if (result == 0) {
                    printf("File not found: %s. Current data was kept.\n", path);
                } else {
                    printf("Could not load %s; current data was kept.\n", path);
                }
            }
        } else if (strcmp(command, "COUNT") == 0 || strcmp(command, "COMMANDS") == 0) {
            char *extra = next_word(&cursor);
            if (extra != NULL) puts("Usage: COUNT");
            else printf("Commands used: %" PRIu64 "\n", commands_used);
        } else if (strcmp(command, "HELP") == 0) {
            char *extra = next_word(&cursor);
            if (extra != NULL) puts("Usage: HELP");
            else print_help();
        } else if (strcmp(command, "EXIT") == 0 || strcmp(command, "QUIT") == 0) {
            char *extra = next_word(&cursor);
            if (extra != NULL) puts("Usage: EXIT");
            else {
                puts("Goodbye.");
                free(line);
                break;
            }
        } else {
            printf("Unknown command: %s. Type HELP for a command list.\n", command);
        }
        free(line);
    }
    store_clear(&store);
    return 0;
}
