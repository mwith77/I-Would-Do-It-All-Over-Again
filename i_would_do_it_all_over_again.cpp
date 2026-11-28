#include <windows.h>
#include <compressapi.h>
#include <intrin.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#undef near
#undef far

#define TLOU_PLUGIN
#include "tlou_plugin_sdk.h"

#pragma comment(lib, "cabinet.lib")

#ifdef _MSC_VER
#define AGAIN_TRY    __try
#define AGAIN_EXCEPT __except (EXCEPTION_EXECUTE_HANDLER)
#define AGAIN_EXCEPT_UNLESS(flag) \
    __except ((flag) ? EXCEPTION_CONTINUE_SEARCH : EXCEPTION_EXECUTE_HANDLER)
#else
#define AGAIN_TRY    if (1)
#define AGAIN_EXCEPT else
#define AGAIN_EXCEPT_UNLESS(flag) else
#endif

static const char* const modBaseName = "i_would_do_it_all_over_again";
static const char* const modTitle = "I Would Do It All Over Again";


static char global_logPath[MAX_PATH];

#define AGAIN_LOG_MOST_BYTES (1024u * 1024u)
#define AGAIN_LOG_LINE_MOST  4096

static SRWLOCK global_logLock = SRWLOCK_INIT;

static void writeLog(const char* fmt, ...) {
    if (!global_logPath[0]) return;
    char line[AGAIN_LOG_LINE_MOST];
    SYSTEMTIME now;
    GetLocalTime(&now);
    int used = sprintf_s(line, "%04u-%02u-%02u %02u:%02u:%02u.%03u  ",
                         now.wYear, now.wMonth, now.wDay, now.wHour,
                         now.wMinute, now.wSecond, now.wMilliseconds);
    if (used < 0) return;
    va_list ap;
    va_start(ap, fmt);
    const int text = _vsnprintf_s(line + used, sizeof(line) - used - 1,
                                  _TRUNCATE, fmt, ap);
    va_end(ap);
    used = text < 0 ? (int)strlen(line) : used + text;
    line[used++] = '\n';

    AcquireSRWLockExclusive(&global_logLock);
    char* out = (char*)malloc(AGAIN_LOG_MOST_BYTES);
    if (out) {
        memcpy(out, line, (size_t)used);
        size_t total = (size_t)used;
        const HANDLE old = CreateFileA(global_logPath, GENERIC_READ,
                                       FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
        if (old != INVALID_HANDLE_VALUE) {
            DWORD got = 0;
            const DWORD room = (DWORD)(AGAIN_LOG_MOST_BYTES - total);
            if (ReadFile(old, out + total, room, &got, nullptr)) {
                LARGE_INTEGER size;
                if (GetFileSizeEx(old, &size) && size.QuadPart > (LONGLONG)got)
                    while (got > 0 && out[total + got - 1] != '\n') --got;
                total += got;
            }
            CloseHandle(old);
        }
        char fresh[MAX_PATH];
        if (sprintf_s(fresh, "%s.new", global_logPath) > 0) {
            const HANDLE file = CreateFileA(fresh, GENERIC_WRITE, 0, nullptr,
                                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                            nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                DWORD wrote = 0;
                const BOOL ok = WriteFile(file, out, (DWORD)total, &wrote, nullptr)
                             && wrote == (DWORD)total;
                CloseHandle(file);
                if (ok) MoveFileExA(fresh, global_logPath, MOVEFILE_REPLACE_EXISTING);
                else DeleteFileA(fresh);
            }
        }
        free(out);
    }
    ReleaseSRWLockExclusive(&global_logLock);
}

static int formatInto(char* out, size_t room, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int written = _vsnprintf_s(out, room, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (written >= 0) return 1;
    out[0] = 0;
    return 0;
}

static void writeStampDate(char* out, size_t room, uint32_t stamp) {
    const __time64_t seconds = stamp;
    struct tm when;
    if (_gmtime64_s(&when, &seconds) != 0) {
        formatInto(out, room, "an unknown date");
        return;
    }
    formatInto(out, room, "%04d-%02d-%02d %02d:%02d:%02d UTC",
               when.tm_year + 1900, when.tm_mon + 1, when.tm_mday,
               when.tm_hour, when.tm_min, when.tm_sec);
}

static void addToList(char* out, size_t room, const char* word) {
    const size_t used = strlen(out);
    if (used + 3 >= room) return;
    _snprintf_s(out + used, room - used, _TRUNCATE, "%s%s", used ? "; " : "",
                word);
}


extern "C" IMAGE_DOS_HEADER __ImageBase;

static const char utf8ByteOrderMark[] = "\xEF\xBB\xBF";

static const char missingSettingMark[] = "\x01missing\x01";

static const char* defaultSettingsText(HMODULE module, DWORD* length) {
    *length = 0;
    const HRSRC found = FindResourceA(module, "DEFAULT_SETTINGS",
                                      (LPCSTR)RT_RCDATA);
    const HGLOBAL loaded = found ? LoadResource(module, found) : nullptr;
    const char* text = loaded ? (const char*)LockResource(loaded) : nullptr;
    if (!text) return nullptr;
    DWORD size = SizeofResource(module, found);
    if (size >= 3 && memcmp(text, utf8ByteOrderMark, 3) == 0) {
        text += 3;
        size -= 3;
    }
    if (!size) return nullptr;
    *length = size;
    return text;
}

static int settingIsPresent(const char* path, const char* section,
                            const char* key) {
    char held[sizeof(missingSettingMark) + 1];
    SetLastError(0);
    GetPrivateProfileStringA(section, key, missingSettingMark, held,
                             (DWORD)sizeof(held), path);
    const DWORD error = GetLastError();
    if (strcmp(held, missingSettingMark) != 0) return 1;
    if (error == ERROR_FILE_NOT_FOUND) return 0;
    SetLastError(error);
    return -1;
}

struct DefaultSetting {
    char section[256];
    char key[256];
    char value[512];
};

static int copyTrimmed(char* out, size_t room, const char* first,
                       const char* last) {
    while (first < last && (*first == ' ' || *first == '\t')) ++first;
    while (last > first && (last[-1] == ' ' || last[-1] == '\t')) --last;
    out[0] = 0;
    if ((size_t)(last - first) >= room) return 0;
    memcpy(out, first, (size_t)(last - first));
    out[last - first] = 0;
    return 1;
}

static int nextDefaultSetting(const char** at, const char* end,
                              DefaultSetting* setting) {
    while (*at < end) {
        const char* first = *at;
        const char* last = first;
        while (last < end && *last != '\r' && *last != '\n') ++last;
        *at = last;
        while (*at < end && (**at == '\r' || **at == '\n')) ++*at;

        while (first < last && (*first == ' ' || *first == '\t')) ++first;
        if (first == last || *first == ';') continue;
        if (*first == '[') {
            const char* close = (const char*)memchr(first, ']',
                                                    (size_t)(last - first));
            if (!close
                || !copyTrimmed(setting->section, sizeof(setting->section),
                                first + 1, close))
                setting->section[0] = 0;
            continue;
        }
        const char* equals = (const char*)memchr(first, '=',
                                                 (size_t)(last - first));
        if (!setting->section[0] || !equals
            || !copyTrimmed(setting->key, sizeof(setting->key), first, equals)
            || !setting->key[0]
            || !copyTrimmed(setting->value, sizeof(setting->value), equals + 1,
                            last))
            continue;
        return 1;
    }
    return 0;
}

static void addMissingSettings(const char* path, const char* text,
                               DWORD length) {
    const char* at = text;
    DefaultSetting setting = {};
    while (nextDefaultSetting(&at, text + length, &setting)) {
        const int present = settingIsPresent(path, setting.section,
                                             setting.key);
        if (present > 0) continue;
        if (present < 0) {
            const DWORD error = GetLastError();
            writeLog("SETTINGS %s could not be read (Windows error %lu), so "
                     "[%s] %s and the settings after it were not looked up, "
                     "and those it lacks take their default values", path,
                     error, setting.section, setting.key);
            return;
        }
        if (!WritePrivateProfileStringA(setting.section, setting.key,
                                        setting.value, path)) {
            const DWORD error = GetLastError();
            writeLog("SETTINGS [%s] %s could not be added to %s (Windows error "
                     "%lu), so it and the settings after it that the file "
                     "lacks take their default values", setting.section,
                     setting.key, path, error);
            return;
        }
    }
}

static void writeDefaultSettings(HMODULE module, const char* path) {
    if (!path || !path[0]) return;
    DWORD length = 0;
    const char* const text = defaultSettingsText(module, &length);
    if (!text) {
        writeLog("SETTINGS the default settings are not built into this DLL, "
                 "so none were written to %s", path);
        return;
    }

    int empty = 0;
    const HANDLE file = CreateFileA(path, GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE
                                        | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND) {
            writeLog("SETTINGS %s could not be read (Windows error %lu), so "
                     "no settings were added to it, and those it lacks take "
                     "their default values", path, error);
            return;
        }
    } else {
        OVERLAPPED whole = {};
        LARGE_INTEGER size = {};
        char first[3] = {};
        DWORD got = 0;
        const BOOL locked = LockFileEx(file, 0, 0, MAXDWORD, MAXDWORD, &whole);
        const BOOL looked = locked && GetFileSizeEx(file, &size)
                            && ReadFile(file, first, (DWORD)sizeof(first),
                                        &got, nullptr);
        const DWORD error = looked ? ERROR_SUCCESS : GetLastError();
        if (locked) UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &whole);
        CloseHandle(file);
        if (!looked) {
            writeLog("SETTINGS %s could not be read (Windows error %lu), so "
                     "no settings were added to it, and those it lacks take "
                     "their default values", path, error);
            return;
        }
        if (size.QuadPart > 0) {
            if (got == sizeof(first)
                && memcmp(first, utf8ByteOrderMark, sizeof(first)) == 0)
                writeLog("SETTINGS %s starts with a UTF-8 byte-order mark, "
                         "which Windows reads as part of its first line, so no "
                         "settings were added to it", path);
            else
                addMissingSettings(path, text, length);
            return;
        }
        empty = 1;
    }

    char newPath[MAX_PATH];
    if (_snprintf_s(newPath, sizeof(newPath), _TRUNCATE, "%s.new", path) < 0) {
        writeLog("SETTINGS %s is too long a path to write the default "
                 "settings beside it", path);
        return;
    }
    const HANDLE out = CreateFileA(newPath, GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                   nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        writeLog("SETTINGS %s could not be made (Windows error %lu), so the "
                 "default settings were not written to %s", newPath, error,
                 path);
        return;
    }
    DWORD written = 0;
    DWORD error = ERROR_SUCCESS;
    if (!WriteFile(out, text, length, &written, nullptr)) error = GetLastError();
    else if (written != length) error = ERROR_WRITE_FAULT;
    else if (!FlushFileBuffers(out)) error = GetLastError();
    if (!CloseHandle(out) && error == ERROR_SUCCESS) error = GetLastError();

    if (error == ERROR_SUCCESS) {
        DWORD kept = ERROR_SUCCESS;
        if (empty) {
            const HANDLE old = CreateFileA(path, DELETE | FILE_READ_ATTRIBUTES,
                                           0, nullptr, OPEN_EXISTING,
                                           FILE_ATTRIBUTE_NORMAL, nullptr);
            if (old == INVALID_HANDLE_VALUE) {
                if (GetLastError() != ERROR_FILE_NOT_FOUND) kept = GetLastError();
            } else {
                LARGE_INTEGER size = {};
                FILE_DISPOSITION_INFO gone = { TRUE };
                if (GetFileSizeEx(old, &size) && size.QuadPart == 0
                    && !SetFileInformationByHandle(old, FileDispositionInfo,
                                                   &gone, (DWORD)sizeof(gone)))
                    kept = GetLastError();
                CloseHandle(old);
            }
        }
        if (kept != ERROR_SUCCESS) {
            DeleteFileA(newPath);
            writeLog("SETTINGS %s is empty and could not be replaced (Windows "
                     "error %lu), so the default settings were not written to "
                     "it, and the settings take their default values", path,
                     kept);
            return;
        }
        if (MoveFileExA(newPath, path, 0)) return;
        error = GetLastError();
    }
    DeleteFileA(newPath);
    if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS) {
        addMissingSettings(path, text, length);
        return;
    }
    writeLog("SETTINGS the default settings could not be written to %s "
             "(Windows error %lu), so the settings take their default values",
             path, error);
}


static const char* const settingsSection = "settings";
static const char* const anySaveKey = "newGamePlusFromAnySave";
static const char* const encounterSelectKey = "encounterSelectNewGame";
static const char* const cinematicSelectKey = "cinematicSelectNewGame";

static char          global_iniPath[MAX_PATH];
static volatile LONG global_anySave = 0;
static volatile LONG global_encounterSelectNewGame = 1;
static volatile LONG global_cinematicSelectNewGame = 1;
static FILETIME      global_iniReadAt;
static FILETIME      global_iniSettlingAt;
static int           global_iniSettling = 0;

static void readSelectSettings(void) {
    if (!global_iniPath[0]) return;
    InterlockedExchange(&global_encounterSelectNewGame,
                        GetPrivateProfileIntA(settingsSection, encounterSelectKey, 1,
                                              global_iniPath) != 0);
    InterlockedExchange(&global_cinematicSelectNewGame,
                        GetPrivateProfileIntA(settingsSection, cinematicSelectKey, 1,
                                              global_iniPath) != 0);
}

static void readSettings(void) {
    InterlockedExchange(&global_anySave,
                        GetPrivateProfileIntA(settingsSection, anySaveKey, 0, global_iniPath) != 0);
    readSelectSettings();
}

static int iniWrittenAt(FILETIME* out) {
    WIN32_FILE_ATTRIBUTE_DATA about;
    if (!global_iniPath[0]
        || !GetFileAttributesExA(global_iniPath, GetFileExInfoStandard, &about))
        return 0;
    *out = about.ftLastWriteTime;
    return 1;
}

static int sameTime(const FILETIME* a, const FILETIME* b) {
    return a->dwLowDateTime == b->dwLowDateTime && a->dwHighDateTime == b->dwHighDateTime;
}

static void lookForNewSettings(void) {
    FILETIME written;
    if (!iniWrittenAt(&written)) return;
    if (sameTime(&written, &global_iniReadAt)) {
        global_iniSettling = 0;
        return;
    }
    if (!global_iniSettling || !sameTime(&written, &global_iniSettlingAt)) {
        global_iniSettlingAt = written;
        global_iniSettling = 1;
        return;
    }
    global_iniReadAt = written;
    global_iniSettling = 0;
    readSettings();
}


#define AGAIN_SMALLEST_POINTER 0x10000ull
#define AGAIN_LARGEST_POINTER  0x00007FFFFFFFFFFFull

static int readQword(uint64_t address, uint64_t* out) {
    if (address < AGAIN_SMALLEST_POINTER || address > AGAIN_LARGEST_POINTER) return 0;
    int ok = 0;
    AGAIN_TRY { *out = *(const uint64_t*)address; ok = 1; }
    AGAIN_EXCEPT { ok = 0; }
    return ok;
}

static int readDword(uint64_t address, unsigned int* out) {
    if (address < AGAIN_SMALLEST_POINTER || address > AGAIN_LARGEST_POINTER) return 0;
    int ok = 0;
    AGAIN_TRY { *out = *(const unsigned int*)address; ok = 1; }
    AGAIN_EXCEPT { ok = 0; }
    return ok;
}

static int readByte(uint64_t address, unsigned char* out) {
    if (address < AGAIN_SMALLEST_POINTER || address > AGAIN_LARGEST_POINTER) return 0;
    int ok = 0;
    AGAIN_TRY { *out = *(const unsigned char*)address; ok = 1; }
    AGAIN_EXCEPT { ok = 0; }
    return ok;
}

static int writeByte(uint64_t address, unsigned char value) {
    if (address < AGAIN_SMALLEST_POINTER || address > AGAIN_LARGEST_POINTER) return 0;
    int ok = 0;
    AGAIN_TRY { *(unsigned char*)address = value; ok = 1; }
    AGAIN_EXCEPT { ok = 0; }
    return ok;
}

static int writeDword(uint64_t address, unsigned int value) {
    if (address < AGAIN_SMALLEST_POINTER || address > AGAIN_LARGEST_POINTER) return 0;
    int ok = 0;
    AGAIN_TRY { *(unsigned int*)address = value; ok = 1; }
    AGAIN_EXCEPT { ok = 0; }
    return ok;
}

static int writeQword(uint64_t address, uint64_t value) {
    if (address < AGAIN_SMALLEST_POINTER || address > AGAIN_LARGEST_POINTER) return 0;
    int ok = 0;
    AGAIN_TRY { *(uint64_t*)address = value; ok = 1; }
    AGAIN_EXCEPT { ok = 0; }
    return ok;
}

static uint64_t global_moduleBase = 0;
static uint64_t global_moduleSize = 0;
static uint64_t global_textBase = 0;
static uint64_t global_textSize = 0;

static int inCode(uint64_t address) {
    return address >= global_textBase
        && address < global_textBase + global_textSize;
}

static int inData(uint64_t address) {
    return address >= global_moduleBase
        && address < global_moduleBase + global_moduleSize && !inCode(address);
}

static int readMemory(uint64_t address, void* out, size_t length) {
    if (address < AGAIN_SMALLEST_POINTER || address > AGAIN_LARGEST_POINTER) return 0;
    int ok = 0;
    AGAIN_TRY { memcpy(out, (const void*)address, length); ok = 1; }
    AGAIN_EXCEPT { ok = 0; }
    return ok;
}

static int copyToGame(uint64_t address, const void* from, size_t length) {
    if (address < AGAIN_SMALLEST_POINTER || address > AGAIN_LARGEST_POINTER) return 0;
    int ok = 0;
    AGAIN_TRY { memcpy((void*)address, from, length); ok = 1; }
    AGAIN_EXCEPT { ok = 0; }
    return ok;
}

typedef int (*OriginalBytesReader)(LoaderHandle, const void*, size_t, void*);
static OriginalBytesReader global_originalBytes = nullptr;

static int readGameBytes(uint64_t address, void* out, size_t length) {
    if (address < AGAIN_SMALLEST_POINTER || address > AGAIN_LARGEST_POINTER) return 0;
    if (global_originalBytes)
        return global_originalBytes(global_loaderHandle, (const void*)address, length,
                                    out);
    return readMemory(address, out, length);
}

static uint64_t idOfName(const char* text) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (const unsigned char* at = (const unsigned char*)text; *at; ++at) {
        hash ^= (uint64_t)*at;
        hash *= 0x100000001B3ull;
    }
    return hash;
}

static uint64_t ripTarget(uint64_t at, int displacement, int end) {
    int32_t word = 0;
    if (!at || !readGameBytes(at + (uint64_t)displacement, &word, sizeof(word)))
        return 0;
    return at + (uint64_t)end + (uint64_t)(int64_t)word;
}


#define AGAIN_PATTERN_MOST_BYTES  128
#define AGAIN_PAIRS               65536
#define AGAIN_PATTERN_PLACES_MOST 4

struct ParsedPattern {
    uint8_t  bytes[AGAIN_PATTERN_MOST_BYTES];
    uint8_t  care[AGAIN_PATTERN_MOST_BYTES];
    int      length;
    int      pairAt;
    int      count;
    uint64_t place[AGAIN_PATTERN_PLACES_MOST];
    int      next;
};

static int parsePattern(const char* text, ParsedPattern* out) {
    out->length = 0;
    out->pairAt = -1;
    if (!text) return 0;
    int length = 0;
    for (const char* at = text; *at; ) {
        while (*at == ' ') ++at;
        if (!*at) break;
        if (length >= AGAIN_PATTERN_MOST_BYTES) return 0;
        if (at[0] == '?' && at[1] == '?') {
            out->bytes[length] = 0;
            out->care[length++] = 0;
            at += 2;
            continue;
        }
        char* stop = nullptr;
        const unsigned long value = strtoul(at, &stop, 16);
        if (!stop || stop == at || value > 0xFF) return 0;
        out->bytes[length] = (uint8_t)value;
        out->care[length++] = 1;
        at = stop;
    }
    for (int i = 0; i + 1 < length && out->pairAt < 0; ++i)
        if (out->care[i] && out->care[i + 1]) out->pairAt = i;
    if (!length || !out->care[0] || out->pairAt < 0) return 0;
    out->length = length;
    return 1;
}

static int bytesMatch(const uint8_t* at, const ParsedPattern* pattern) {
    for (int i = 0; i < pattern->length; ++i)
        if (pattern->care[i] && at[i] != pattern->bytes[i]) return 0;
    return 1;
}

static int codeMatches(uint64_t address, const char* text) {
    ParsedPattern pattern;
    if (!parsePattern(text, &pattern) || !inCode(address)
        || !inCode(address + (uint64_t)pattern.length - 1))
        return 0;
    uint8_t held[AGAIN_PATTERN_MOST_BYTES];
    return readGameBytes(address, held, (size_t)pattern.length)
        && bytesMatch(held, &pattern);
}

static int codeHoldsValue(uint64_t address, const char* text, uint32_t value,
                          size_t valueBytes) {
    ParsedPattern pattern;
    uint32_t held = 0;
    return valueBytes <= sizeof(held) && parsePattern(text, &pattern)
        && codeMatches(address, text)
        && inCode(address + (uint64_t)pattern.length + valueBytes - 1)
        && readGameBytes(address + (uint64_t)pattern.length, &held, valueBytes)
        && held == value;
}

#define AGAIN_SEARCH_BLOCK_BYTES (1024u * 1024u)

#define AGAIN_CALLS_MOST 32
#define AGAIN_CALL       0xE8
#define AGAIN_CALL_BYTES 5

struct CallSearch {
    uint64_t target;
    uint64_t call[AGAIN_CALLS_MOST];
    int      count;
};

static int findPatterns(ParsedPattern* patterns, int count, CallSearch* calls, int callCount) {
    for (int p = 0; p < count; ++p) {
        patterns[p].count = 0;
        memset(patterns[p].place, 0, sizeof(patterns[p].place));
        patterns[p].next = -1;
    }
    int searchCalls = 0;
    for (int c = 0; c < callCount; ++c) {
        calls[c].count = 0;
        if (calls[c].target) searchCalls = 1;
    }
    int* head = (int*)malloc(AGAIN_PAIRS * sizeof(int));
    if (!head) return 0;
    for (int k = 0; k < AGAIN_PAIRS; ++k) head[k] = -1;
    for (int p = count - 1; p >= 0; --p) {
        ParsedPattern* one = &patterns[p];
        if (!one->length) continue;
        const int pair = one->bytes[one->pairAt] | (one->bytes[one->pairAt + 1] << 8);
        one->next = head[pair];
        head[pair] = p;
    }

    const uint64_t size = global_textSize;
    const uint64_t margin = AGAIN_PATTERN_MOST_BYTES;
    uint8_t* block = (uint8_t*)malloc(AGAIN_SEARCH_BLOCK_BYTES + 2 * margin);
    int read = block != nullptr;
    for (uint64_t from = 0; read && from + 1 < size; from += AGAIN_SEARCH_BLOCK_BYTES) {
        const uint64_t first = from > margin ? from - margin : 0;
        const uint64_t to = from + AGAIN_SEARCH_BLOCK_BYTES < size - 1
                          ? from + AGAIN_SEARCH_BLOCK_BYTES : size - 1;
        const uint64_t last = to + margin < size ? to + margin : size;
        if (!readGameBytes(global_textBase + first, block, (size_t)(last - first))) {
            read = 0;
            break;
        }
        for (uint64_t i = from; i < to; ++i) {
            const uint8_t* at = block + (i - first);
            if (searchCalls && at[0] == AGAIN_CALL && i + AGAIN_CALL_BYTES <= size) {
                int32_t distance = 0;
                memcpy(&distance, at + 1, sizeof(distance));
                const uint64_t called = global_textBase + i + AGAIN_CALL_BYTES
                                      + (uint64_t)(int64_t)distance;
                for (int c = 0; c < callCount; ++c) {
                    CallSearch* one = &calls[c];
                    if (!one->target || called != one->target) continue;
                    if (one->count < AGAIN_CALLS_MOST)
                        one->call[one->count] = global_textBase + i;
                    if (one->count <= AGAIN_CALLS_MOST) ++one->count;
                }
            }
            for (int p = head[at[0] | (at[1] << 8)]; p >= 0; p = patterns[p].next) {
                ParsedPattern* one = &patterns[p];
                if (i < (uint64_t)one->pairAt) continue;
                const uint64_t start = i - (uint64_t)one->pairAt;
                if (start + (uint64_t)one->length > size
                    || !bytesMatch(block + (start - first), one))
                    continue;
                if (one->count < AGAIN_PATTERN_PLACES_MOST)
                    one->place[one->count++] = global_textBase + start;
            }
        }
    }
    free(block);
    free(head);
    if (!read) {
        for (int p = 0; p < count; ++p) patterns[p].count = 0;
        for (int c = 0; c < callCount; ++c) calls[c].count = 0;
    }
    return read;
}

static uint64_t onlyPlace(const ParsedPattern* pattern) {
    return pattern->count == 1 ? pattern->place[0] : 0;
}

#define AGAIN_JUMP 0xE9
#define AGAIN_NOP  0x90
#define AGAIN_JUMP_BYTES 5

static int siteUsable(uint64_t site, const char* original, int length) {
    if (!site) return 0;
    if (codeMatches(site, original)) return 1;
    unsigned char opening = 0;
    if (!readByte(site, &opening) || opening != AGAIN_JUMP) return 0;
    for (int i = AGAIN_JUMP_BYTES; i < length; ++i) {
        unsigned char filler = 0;
        if (!readByte(site + (uint64_t)i, &filler) || filler != AGAIN_NOP) return 0;
    }
    return 1;
}

#define AGAIN_PART_ONE_STAMP 0x685BEBE1u
#define AGAIN_PART_TWO_STAMP 0x687DF976u

#define AGAIN_GAME_NEITHER  0
#define AGAIN_GAME_PART_ONE 1
#define AGAIN_GAME_PART_TWO 2

static int global_game = AGAIN_GAME_NEITHER;

static int gameOfProcess(void) {
    const uint32_t stamp = loaderGameTimeDateStamp();
    if (stamp == AGAIN_PART_ONE_STAMP) return AGAIN_GAME_PART_ONE;
    if (stamp == AGAIN_PART_TWO_STAMP) return AGAIN_GAME_PART_TWO;
    const char* exe = loaderGameExeName();
    if (!exe) return AGAIN_GAME_NEITHER;
    if (_stricmp(exe, "tlou-ii.exe") == 0 || _stricmp(exe, "tlou-ii-l.exe") == 0)
        return AGAIN_GAME_PART_TWO;
    if (_stricmp(exe, "tlou-i.exe") == 0 || _stricmp(exe, "tlou-i-l.exe") == 0)
        return AGAIN_GAME_PART_ONE;
    return AGAIN_GAME_NEITHER;
}


#define AGAIN_LIST_COUNT          0x00
#define AGAIN_LIST_ENTRIES        0x08
#define AGAIN_ENTRY_BYTES         0x68
#define AGAIN_ENTRY_TASK          0x18
#define AGAIN_ENTRY_START_POINT   0x40
#define AGAIN_LIST_MOST           1024
#define AGAIN_ORDER_NODES         0x30
#define AGAIN_NODE_ID             0x28
#define AGAIN_ORDER_NODES_MOST(stride) (((stride) - AGAIN_ORDER_NODES) / 8u)

#define AGAIN_MODE_NONE        0xFFFFFFFFu
#define AGAIN_MODE_CHAPTERS    0u
#define AGAIN_MODE_ENCOUNTERS  1u
#define AGAIN_MODE_CINEMATICS  2u

static const char* const gameCompleteName = "SAVE_GAME_IS_COMPLETE";
static const char* const defaultStartPointName = "default";

typedef uint64_t (*DataSourceGetter)(void);
typedef int      (*RowIndexGetter)(uint64_t source, int row);
typedef uint64_t (*ModeListGetter)(int mode);
typedef uint64_t (*OrderedListGetter)(int* story, char fromSave);

static DataSourceGetter  global_dataSource = nullptr;
static RowIndexGetter    global_rowIndex = nullptr;
static ModeListGetter    global_modeList = nullptr;
static OrderedListGetter global_orderedList = nullptr;
static unsigned          global_orderedStride = 0;
static uint64_t          global_storyNowAt = 0;
static uint64_t          global_modeAt = 0;
static uint64_t          global_gameCompleteId = 0;
static uint64_t          global_defaultStartPointId = 0;

static int listOf(uint64_t list, unsigned* count, uint64_t* entries) {
    unsigned n = 0;
    uint64_t first = 0;
    if (!list || !readDword(list + AGAIN_LIST_COUNT, &n)
        || !readQword(list + AGAIN_LIST_ENTRIES, &first)
        || n > AGAIN_LIST_MOST || (n && !first))
        return 0;
    *count = n;
    *entries = first;
    return 1;
}


#define AGAIN_STORIES        2

struct SelectPoint {
    uint64_t task;
    uint64_t startPoint;
    uint64_t loadout;
    uint8_t  kind;
    uint8_t  number;
    uint8_t  chapter;
};

struct SelectStory {
    const SelectPoint* point;
    int                count;
};

static const SelectPoint partOneMainStoryPoints[] = {
    { 0xCFCCB229E125CD9Cull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 1, 1 },  // chapter 1 home-hom-intro
    { 0xCFCCB229E125CD9Cull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 1, 1 },  // cinematic 1 home-hom-intro
    { 0xEEEFF838825C0B8Full, 0x0000000000000000ull, 0x0000000000000000ull, 2, 2, 1 },  // cinematic 2 home-hom-losing-daughter
    { 0xAC91F666B06F42B2ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 2, 2 },  // chapter 2 military-city-mil-street-start
    { 0x767EA56E286F3E65ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 3, 3 },  // chapter 3 military-city-mil-exterior-in-the-tunnel
    { 0x911BBBC9C1102A1Full, 0x0000000000000000ull, 0x0000000000000000ull, 0, 4, 4 },  // chapter 4 military-city-mil-city-back-to-city
    { 0x6228C7F28D45699Dull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 1, 4 },  // encounter 1 military-city-mil-city-warehouse-courtyard-1
    { 0xE15E198790BA9F6Dull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 2, 4 },  // encounter 2 military-city-mil-city-enter-docks
    { 0xFE57F853C2E98864ull, 0x0000000000000000ull, 0x934162215CAA7A8Bull, 2, 3, 4 },  // cinematic 3 military-city-mil-meet-marlene
    { 0xD77922266A2B3483ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 5, 5 },  // chapter 5 military-city-mil-escape-alley
    { 0x3FBC0C3D08CF48FCull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 3, 5 },  // encounter 3 military-city-mil-escape-overpass-start
    { 0x5C2429577D8A806Bull, 0x0000000000000000ull, 0x934162215CAA7A8Bull, 2, 4, 5 },  // cinematic 4 military-city-mil-split-ways
    { 0xEF37B2EFD61A24C7ull, 0x0000000000000000ull, 0x934162215CAA7A8Bull, 2, 5, 5 },  // cinematic 5 military-city-mil-ellie-joel-moment-a
    { 0x856B71C5545D3E44ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 6, 6 },  // chapter 6 outskirts-out-wasteland-elevator-start
    { 0x3A9160CDC703BE6Full, 0x0000000000000000ull, 0x934162215CAA7A8Bull, 2, 6, 6 },  // cinematic 6 outskirts-mil-ellie-infected
    { 0xCEE1884BDA5AA908ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 4, 6 },  // encounter 4 outskirts-out-wasteland-street
    { 0x9FF517B0FAE33A22ull, 0x0000000000000000ull, 0xC3B9C92FAAECA022ull, 2, 7, 6 },  // cinematic 7 outskirts-out-what-now
    { 0xB0AB760AF7A6263Cull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 7, 7 },  // chapter 7 outskirts-out-wasteland-broken-bridge
    { 0x640153AC9A16B42Cull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 5, 7 },  // encounter 5 outskirts-out-downtown-tilted-building-infected-cafeteria-fight
    { 0x791A44C77071B6DBull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 6, 7 },  // encounter 6 outskirts-out-downtown-tilted-building-infected-basement-sneak
    { 0xC52E7F4D3DE4152Bull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 8, 8 },  // chapter 8 outskirts-out-downtown-state-house-loading-dock
    { 0x4105C9E7748160F8ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 7, 8 },  // encounter 7 outskirts-out-downtown-state-house-concession-fight
    { 0xB0A0D524F92D5079ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 8, 8 },  // encounter 8 outskirts-out-downtown-state-house-penthouse-fight
    { 0x3BB32DACF416F7A2ull, 0x0000000000000000ull, 0xC3B6A32FAAEA29B9ull, 2, 8, 8 },  // cinematic 8 outskirts-out-vantage-point
    { 0x4AC65AE812106DA1ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 9, 9 },  // chapter 9 outskirts-out-park-alley-igc
    { 0xC0A8BC7BF102F1EBull, 0x0000000000000000ull, 0xC3B6A32FAAEA29B9ull, 2, 9, 9 },  // cinematic 9 outskirts-out-military-confrontation
    { 0x33F1632B2CCE35C5ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 9, 9 },  // encounter 9 outskirts-out-capitol-hallway-combat
    { 0xEFCA7DC5803C4DFCull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 10, 9 },  // encounter 10 outskirts-out-capitol-lower-combat
    { 0x2B8814749A94F355ull, 0x0000000000000000ull, 0xC3B3492FAAE75AF4ull, 2, 10, 9 },  // cinematic 10 outskirts-out-joel-grieves
    { 0x5251A47CCAF84729ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 10, 10 },  // chapter 10 bills-bil-intro-start
    { 0xAA3DE7B8A784DC61ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 11, 10 },  // encounter 11 bills-bil-warehouse-snare
    { 0x81327E90E14B1028ull, 0x0000000000000000ull, 0x28EA76D9F93BF035ull, 2, 11, 10 },  // cinematic 11 bills-bill-enter-safehouse
    { 0x7691148E3AAC87BAull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 11, 11 },  // chapter 11 bills-bil-bar-start
    { 0x8F8F595A36026062ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 12, 11 },  // encounter 12 bills-bil-bar-street-fight
    { 0x1FA16BF15D5DDE34ull, 0x0000000000000000ull, 0x7F10FD2EEFD687AAull, 2, 12, 11 },  // cinematic 12 bills-bill-get-guns
    { 0x89133A99B5759B38ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 12, 12 },  // chapter 12 bills-bil-church-start
    { 0x9955AF421F00A3F9ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 13, 12 },  // encounter 13 bills-bil-church-graveyard
    { 0x363E104E06C3D478ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 14, 12 },  // encounter 14 bills-bil-residential-backyards-start
    { 0xC84DB290431B553Dull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 15, 12 },  // encounter 15 bills-bil-residential-street-start
    { 0xC18DF8B6F34C1D7Full, 0x0000000000000000ull, 0x7F0A1D2EEFD09F5Cull, 2, 13, 12 },  // cinematic 13 bills-bill-no-battery
    { 0x0B95A2C8809BA1ECull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 13, 13 },  // chapter 13 bills-bil-highschool-shop-start
    { 0xE39EA032AE52C56Bull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 16, 13 },  // encounter 16 bills-bil-highschool-hall-start
    { 0xE90C9994C46B35ABull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 17, 13 },  // encounter 17 bills-bil-highschool-gym-fight
    { 0x63014349E2893B2Dull, 0x0000000000000000ull, 0x7F0A1D2EEFD09F5Cull, 2, 14, 13 },  // cinematic 14 bills-bill-find-truck
    { 0xC4FA74CE63A0531Full, 0x0000000000000000ull, 0x0000000000000000ull, 1, 18, 13 },  // encounter 18 bills-bil-escape-truck-push-start
    { 0x9C22AB8244570B6Aull, 0x0000000000000000ull, 0x7F0A1D2EEFD09F5Cull, 2, 15, 13 },  // cinematic 15 bills-bill-bye-bill
    { 0x2251282FF2F52822ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 14, 14 },  // chapter 14 hunter-city-hun-underpass-intro
    { 0x5B49AB44C858E36Eull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 19, 14 },  // encounter 19 hunter-city-hun-underpass-fight
    { 0x73382122011A5D3Bull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 20, 14 },  // encounter 20 hunter-city-hun-checkpoint-fight
    { 0xC1D348E605DDFE97ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 21, 14 },  // encounter 21 hunter-city-hun-checkpoint-bookstore
    { 0x717DA293F82B2802ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 15, 15 },  // chapter 15 hunter-city-hun-hotel-lobby-traverse
    { 0x8A1833570831A374ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 22, 15 },  // encounter 22 hunter-city-hun-hotel
    { 0xFAE5D170E51D3466ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 23, 15 },  // encounter 23 hunter-city-hun-hotel-servicearea-infected-nest-ambush
    { 0x60DFFDD5E3ADB160ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 24, 15 },  // encounter 24 hunter-city-hun-hotel-kitchen-restaurant-fight
    { 0x7D363212705C7B28ull, 0x0000000000000000ull, 0x2A3DC20C954523B6ull, 2, 16, 15 },  // cinematic 16 hunter-city-hun-ellie-gun
    { 0x57A68B1048F33B44ull, 0x0000000000000000ull, 0x2A3DC20C954523B6ull, 2, 17, 15 },  // cinematic 17 hunter-city-hun-ellie-rifle
    { 0x5809582EEA6016B1ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 16, 16 },  // chapter 16 hunter-city-hun-financial-plaza-fight
    { 0x5809582EEA6016B1ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 25, 16 },  // encounter 25 hunter-city-hun-financial-plaza-fight
    { 0xDE13112FFEDC945Dull, 0x0000000000000000ull, 0x2A3DC20C954523B6ull, 2, 18, 16 },  // cinematic 18 hunter-city-hun-ellie-rifle-post
    { 0xF1014370FF96F520ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 26, 16 },  // encounter 26 hunter-city-hun-financial-libertyave-fight
    { 0x77D914E7BE3A2963ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 27, 16 },  // encounter 27 hunter-city-hun-financial-chase-start
    { 0xD72F11C880E6D486ull, 0x0000000000000000ull, 0x2A41240C95480013ull, 2, 19, 16 },  // cinematic 19 hunter-city-hun-meet-henry-sam-1
    { 0x20C986CA00497D71ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 17, 17 },  // chapter 17 hunter-city-hun-camp-apartment-start
    { 0x7822358A9876DBCBull, 0x0000000000000000ull, 0x2A41240C95480013ull, 2, 20, 17 },  // cinematic 20 hunter-city-hun-overlook-camp
    { 0x7F8C659604EDF47Aull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 28, 17 },  // encounter 28 hunter-city-hun-camp-street-fight
    { 0xF39DD3AB21733660ull, 0x0000000000000000ull, 0x2A41240C95480013ull, 2, 21, 17 },  // cinematic 21 hunter-city-hun-jump-off-bridge
    { 0x37B3493160038D62ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 18, 18 },  // chapter 18 suburbs-sub-riverbank-start
    { 0x59C4CC379AF346F3ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 29, 18 },  // encounter 29 suburbs-sub-sewer-old-camp-proper-start
    { 0x84D7A9659F27AA41ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 30, 18 },  // encounter 30 suburbs-sub-sewer-infected-holdout-fight
    { 0xD18873B5F9D506D7ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 19, 19 },  // chapter 19 suburbs-sub-exploration-start
    { 0x923DA77DF48113DDull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 31, 19 },  // encounter 31 suburbs-sub-sniper-combat
    { 0x83E0FC200FCD7C84ull, 0x0000000000000000ull, 0x9B844AEC7D12360Eull, 2, 22, 19 },  // cinematic 22 suburbs-sub-sniper-outro
    { 0xCB3DD8408DC40821ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 20, 20 },  // chapter 20 tommys-dam-tom-path-start
    { 0x27717F69E5877863ull, 0x0000000000000000ull, 0x9B844AEC7D12360Eull, 2, 23, 20 },  // cinematic 23 tommys-dam-tom-reunited-with-tommy
    { 0x7C63642DDE831E24ull, 0x0000000000000000ull, 0x9B844AEC7D12360Eull, 2, 24, 20 },  // cinematic 24 tommys-dam-tom-what-to-do-with-ellie
    { 0x5C9227F4AE5532FCull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 32, 20 },  // encounter 32 tommys-dam-tom-dam-turbinehall-fight-start
    { 0x03E19B05EB26A801ull, 0x0000000000000000ull, 0x5FA20AF74C8FBDF1ull, 2, 25, 20 },  // cinematic 25 tommys-dam-tom-ellie-is-gone
    { 0xCC91FFDCB3B415F6ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 21, 21 },  // chapter 21 tommys-dam-tom-road-find-ellie-start
    { 0x835EA2B9D4A87AEAull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 33, 21 },  // encounter 33 tommys-dam-tom-road-find-ellie-ambush
    { 0xCACA3B2609854CABull, 0x0000000000000000ull, 0x5FA20AF74C8FBDF1ull, 2, 26, 21 },  // cinematic 26 tommys-dam-tom-ellie-reunite
    { 0xE307EBF6BB176A7Dull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 34, 21 },  // encounter 34 tommys-dam-tom-ranch-fight-upper
    { 0x73E0BBE43C6F9454ull, 0x0000000000000000ull, 0x5FA20AF74C8FBDF1ull, 2, 27, 21 },  // cinematic 27 tommys-dam-tom-bye-tommy-1
    { 0x87B50B73F8A78B0Dull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 22, 22 },  // chapter 22 university-uni-start-1
    { 0x40BE73E695CD786Dull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 35, 22 },  // encounter 35 university-uni-1-library-combat
    { 0x6A71B2D5D456C1A7ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 36, 22 },  // encounter 36 university-uni-2-dorms-nest-start
    { 0x3C12492B0CEB6100ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 23, 23 },  // chapter 23 university-uni-4-lab-start
    { 0x1097A30E7A6A84F9ull, 0x0000000000000000ull, 0xC6046616990327D9ull, 2, 28, 23 },  // cinematic 28 university-uni-ambush
    { 0xFFCFF520E19B7E53ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 37, 23 },  // encounter 37 university-uni-4-lab-exit-combat
    { 0x27D915C1BE3FAE0Eull, 0x0000000000000000ull, 0xC6046616990327D9ull, 2, 29, 23 },  // cinematic 29 university-uni-escape
    { 0x3FAF7126466EEEA0ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 24, 24 },  // chapter 24 lakeside-lak-forest-deer-hunt-start-pre
    { 0x8F50A5B5BB1A9BD0ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 38, 24 },  // encounter 38 lakeside-lak-forest-deer-hunt-start
    { 0x15496743CB6C3AB3ull, 0x0000000000000000ull, 0x5AF49C860E4C83ABull, 2, 30, 24 },  // cinematic 30 lakeside-lak-mining-camp
    { 0x7DFEE4FC3C909FA2ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 39, 24 },  // encounter 39 lakeside-lak-mine-defend-start
    { 0x62284A097C75A76Cull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 40, 24 },  // encounter 40 lakeside-lak-mine-elevator-defend
    { 0x7A3EDA6AA47B8AA1ull, 0x0000000000000000ull, 0x5AFEC2860E5518C2ull, 2, 31, 24 },  // cinematic 31 lakeside-lak-shack-reveal
    { 0x1449831FE903AFC4ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 25, 25 },  // chapter 25 lakeside-lak-ellie-leaves-hideout-on-horse-igc-pre
    { 0xA55F20615D3066D7ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 41, 25 },  // encounter 41 lakeside-lak-resort-beach-fight
    { 0x8B7187B9AC9684B7ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 42, 25 },  // encounter 42 lakeside-lak-resort-lodge-fight
    { 0xB3A3EFB03A4B2233ull, 0x0000000000000000ull, 0xC6046616990327D9ull, 2, 32, 25 },  // cinematic 32 lakeside-lak-kitchen-awake
    { 0xEFE4C004155A61BAull, 0x0000000000000000ull, 0xC6046616990327D9ull, 2, 33, 25 },  // cinematic 33 lakeside-lak-cabin-torture
    { 0xE83FCEFF23AFCB9Full, 0x0000000000000000ull, 0x0000000000000000ull, 1, 43, 25 },  // encounter 43 lakeside-lak-town-street-ellie-escape-pet-shop-start
    { 0x9FDA8C6957CAEF84ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 44, 25 },  // encounter 44 lakeside-lak-town-steakhouse-david-fight-phase-1
    { 0xB7DF3207CC2CD6BCull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 45, 25 },  // encounter 45 lakeside-lak-town-approach-joel-fight
    { 0x2F223367F1737A40ull, 0x0000000000000000ull, 0x5B059A860E5AF378ull, 2, 34, 25 },  // cinematic 34 lakeside-lak-kill-david
    { 0x93678B3C50308CAFull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 26, 26 },  // chapter 26 wild-wild-start-1
    { 0x8B1977ABFB4AB12Cull, 0x0000000000000000ull, 0x1E13AE732E18CF71ull, 2, 35, 26 },  // cinematic 35 wild-wld-wild-animals
    { 0x47550FC315F065F1ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 27, 27 },  // chapter 27 wild-wild-2-tunnel-entrance
    { 0x6D7E60A239CCCB72ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 46, 27 },  // encounter 46 wild-wild-3-underground-combat-start
    { 0x887490545F15DA33ull, 0x0000000000000000ull, 0xA5B54FC64454F744ull, 2, 36, 27 },  // cinematic 36 wild-wld-ellie-drowns
    { 0x5735B160EE5D66B5ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 28, 28 },  // chapter 28 lab-lab-start-1
    { 0x0A2E7569F27D9860ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 47, 28 },  // encounter 47 lab-lab-lower-floor-combat
    { 0xAC4B58B06FFDA33Aull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 48, 28 },  // encounter 48 lab-lab-top-floor-combat
    { 0x373DBC499BE4532Aull, 0x0000000000000000ull, 0x8E1F2D6C8BE5208Bull, 2, 37, 28 },  // cinematic 37 lab-end-lab-escape-01
    { 0x137E1C62BBFF1B22ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 29, 29 },  // chapter 29 lab-lab-3-post-jump-out-of-jeep
    { 0x91AB584921C66C2Full, 0x0000000000000000ull, 0x5B059A860E5AF378ull, 2, 38, 29 },  // cinematic 38 lab-end-game-outro
};

static const SelectPoint partOneLeftBehindPoints[] = {
    { 0xD3B974AE038C3E9Bull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 1, 0 },  // cinematic 1 mall-dlc-uni-intro
    { 0x63C61A0DAF062BB8ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 1, 1 },  // chapter 1 mall-mal-col-entrance-enter-mall
    { 0xFC33341AB28447A7ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 2, 2 },  // chapter 2 mall-mal-qz-corridor-transition-igc
    { 0x779A22B79B1B0AF5ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 3, 3 },  // chapter 3 mall-mal-col-atrium-explore-intro
    { 0x1DBE4F1F920559D6ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 1, 3 },  // encounter 1 mall-mal-col-loadingdock-fight
    { 0xE5CB902292399B7Bull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 2, 3 },  // encounter 2 mall-mal-col-petstore-fight
    { 0xE3C155A4F0706CA7ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 4, 4 },  // chapter 4 mall-mal-qz-atrium-reveal-carousel-return-igc
    { 0x81B9F76CD4C7CE65ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 2, 4 },  // cinematic 2 mall-qz-arcade-post
    { 0x1FC0A020BC5F3128ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 3, 4 },  // cinematic 3 mall-qz-dep-store-watergun-intro
    { 0x39FD90152C4ED577ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 3, 4 },  // encounter 3 mall-mal-qz-deptstore-waterfight-phase-1
    { 0x0A4E67BEA74BFE73ull, 0x0000000000000000ull, 0xDCD29078232B3477ull, 2, 4, 4 },  // cinematic 4 mall-qz-dep-store-dance
    { 0x62056B0B27843BB5ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 5, 5 },  // chapter 5 mall-mal-col-return-start
    { 0x8BF08FC3625F7B1Aull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 4, 5 },  // encounter 4 mall-mal-col-return-cannibals-intro-fight
    { 0x835BCE313938593Bull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 5, 5 },  // encounter 5 mall-mal-col-return-storage-fight
    { 0x2E4397B69F69B7DEull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 6, 5 },  // encounter 6 mall-mal-col-return-dollar-store-fight
    { 0xB5DE198A9C06D654ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 7, 5 },  // encounter 7 mall-mal-col-entrance-save-joel-fight
    { 0xEB0BC4AEF607FD8Dull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 6, 6 },  // chapter 6 mall-mal-qz-escape-start-igc
    { 0xAA6F4CB6B074D65Aull, 0x0000000000000000ull, 0xDCD29078232B3477ull, 2, 5, 6 },  // cinematic 5 mall-qz-escape-aftermath
};

static const SelectPoint partTwoMainStoryPoints[] = {
    { 0x797EA53EACB59CDDull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 1, 1 },  // chapter 1 prologue
    { 0x797EA53EACB59CDDull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 1, 1 },  // cinematic 1
    { 0x104F8CB5820234FCull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 2, 1 },  // cinematic 2 efg-prologue-jackson-gate
    { 0xFA6B59972119DBAFull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 3, 1 },  // cinematic 3 efg-guitar-flashback
    { 0x512BC80540F80E35ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 2, 2 },  // chapter 2
    { 0x512BC80540F80E35ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 4, 2 },  // cinematic 4 pat-ellie-at-home
    { 0x79C41045B14B8FB4ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 5, 2 },  // cinematic 5 pat-seth-apology
    { 0x36EFB4526A7F847Bull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 6, 2 },  // cinematic 6 pat-dina-the-next-day
    { 0x0E475AC29B22677Cull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 7, 2 },  // cinematic 7 patrol-jackson-pat-jackson-assignments
    { 0xB2E06E966BB89C7Eull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 3, 3 },  // chapter 3 overlook
    { 0xB2E06E966BB89C7Eull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 8, 3 },  // cinematic 8 tracking-tra-waking-up
    { 0x9D138A174F8F1ABDull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 9, 3 },  // cinematic 9 tracking-tra-we-should-turn-back
    { 0x6CF5A1A9A8DE752Eull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 4, 4 },  // chapter 4 patrol
    { 0xB24C9316242A5412ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 1, 4 },  // encounter 1 patrol-pat-supermarket-mixed-combat
    { 0xB0A7178819A851EBull, 0x0000000000000000ull, 0xCE76D64B3EA7098Aull, 2, 10, 4 },  // cinematic 10 pat-grow-building-hang
    { 0x713F1FD2139763C8ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 5, 5 },  // chapter 5 swarmed
    { 0xEC95A99AD72D7537ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 11, 5 },  // cinematic 11 tra-certain-death
    { 0xC20F5AE573A1A5F6ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 2, 5 },  // encounter 2 tra-horde-joel-tommy-escape
    { 0xC0DDAC005BD7847Dull, 0x0000000000000000ull, 0x8929C5C4E6E177A3ull, 2, 12, 5 },  // cinematic 12 tra-escape-plan-argument
    { 0x34CE6993DFB5683Dull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 6, 6 },  // chapter 6 chalet
    { 0x34CE6993DFB5683Dull, 0x0000000000000000ull, 0xCE76D64B3EA7098Aull, 2, 13, 6 },  // cinematic 13 patrol-chalet-pat-grow-building-jesse
    { 0xD4039F9D8B81AA7Bull, 0x0000000000000000ull, 0x8929C5C4E6E177A3ull, 2, 14, 6 },  // cinematic 14
    { 0x680F9A76D0BDB7AFull, 0x0000000000000000ull, 0xCE76D64B3EA7098Aull, 2, 15, 6 },  // cinematic 15 pat-rescue-joel-fail-a
    { 0x2E4F42DBF2847EC5ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 7, 7 },  // chapter 7
    { 0x2E4F42DBF2847EC5ull, 0x0000000000000000ull, 0xCE76D64B3EA7098Aull, 2, 16, 7 },  // cinematic 16 pat-ellie-talks-to-tommy
    { 0xEB53D9AF7A50FA2Full, 0x0000000000000000ull, 0xCE76D64B3EA7098Aull, 2, 17, 7 },  // cinematic 17 pat-marias-plea
    { 0x0AFF036692BC0556ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 8, 8 },  // chapter 8 gate
    { 0x403C78D7F274AEBBull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 9, 9 },  // chapter 9 downtown
    { 0x3CE84DDCECB36625ull, 0xECE7EB47E1985B50ull, 0x0000000000000000ull, 1, 3, 9 },  // encounter 3 seattle-arrival-sea-hub-explore sanctuary-infected
    { 0x3CE84DDCECB36625ull, 0x1A7A178FE8605E9Dull, 0x0000000000000000ull, 1, 4, 9 },  // encounter 4 seattle-arrival-sea-hub-explore courthouse-entry
    { 0x3CE84DDCECB36625ull, 0xCD5D4F9B20C2BB53ull, 0x0000000000000000ull, 1, 5, 9 },  // encounter 5 seattle-arrival-sea-hub-explore courthouse-fight
    { 0x3CE84DDCECB36625ull, 0x62E441FB943A0C76ull, 0x0000000000000000ull, 1, 6, 9 },  // encounter 6 seattle-arrival-sea-hub-explore bank-lobby
    { 0x3CE84DDCECB36625ull, 0xD9FB5CD03E0B0F2Cull, 0x0000000000000000ull, 1, 7, 9 },  // encounter 7 seattle-arrival-sea-hub-explore hotel-courtyard-fight
    { 0x3CE84DDCECB36625ull, 0xD8BE7977C12465D8ull, 0x0000000000000000ull, 2, 18, 9 },  // cinematic 18 seattle-arrival-sea-hub-explore guitar-cute-beat
    { 0x3CE84DDCECB36625ull, 0x8974C3F1E6EFD788ull, 0x0000000000000000ull, 2, 19, 9 },  // cinematic 19 seattle-arrival-sea-hub-explore sea-wlf-torture
    { 0x1D24D798BF6D6307ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 10, 10 },  // chapter 10
    { 0x1D24D798BF6D6307ull, 0x0000000000000000ull, 0xAC83FCE486BE9B93ull, 2, 20, 10 },  // cinematic 20 joe-school-interrogation
    { 0x5637A2F84B28C39Eull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 8, 10 },  // encounter 8 jordan-escape-joe-school-fight
    { 0x856BC0EACE26BB15ull, 0x0000000000000000ull, 0x444C5C9FBE229EE1ull, 2, 21, 10 },  // cinematic 21 joe-school-evidence
    { 0x29B1396B76AD97DFull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 11, 11 },  // chapter 11 watchtower-wat-explore-start
    { 0x63E53B8A2C809F5Bull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 9, 11 },  // encounter 9 wat-explore-capitol-hill
    { 0xFCC9E72B5A14F26Cull, 0x0000000000000000ull, 0xFF98B6B5B1FCE7E4ull, 2, 22, 11 },  // cinematic 22 wat-find-horse
    { 0x848DBB9F54530ED7ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 12, 12 },  // chapter 12 watchtower-wat-watchtower-approach-start
    { 0x138452F2B5519189ull, 0x0000000000000000ull, 0xFF98B6B5B1FCE7E4ull, 2, 23, 12 },  // cinematic 23 wat-find-leah
    { 0x1957F783CCD9F6E5ull, 0xEC9990D67F4BA1D4ull, 0x0000000000000000ull, 1, 10, 12 },  // encounter 10 watchtower-wat-watchtower-escape studio-intro
    { 0x5907F557D6D5D728ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 13, 13 },  // chapter 13 watchtower-wat-infected-tunnels-escape-tunnel
    { 0x1CE169699A9A246Full, 0x0000000000000000ull, 0x0000000000000000ull, 1, 11, 13 },  // encounter 11 watchtower-wat-infected-tunnels-station-fight
    { 0x56D8AB7F55DA3524ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 12, 13 },  // encounter 12 wat-infected-tunnels-shambler-intro-fight
    { 0x891A81D21F1E19B7ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 13, 13 },  // encounter 13 watchtower-wat-infected-tunnels-shambler-fight
    { 0x25B7B60DC733399Full, 0x0000000000000000ull, 0x7D6463BCA1312A35ull, 2, 24, 13 },  // cinematic 24 wat-seattle-tunnels
    { 0xF169ED049307167Cull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 14, 14 },  // chapter 14 theater
    { 0xF169ED049307167Cull, 0x0000000000000000ull, 0x7D6463BCA1312A35ull, 2, 25, 14 },  // cinematic 25 the-theater-arrival
    { 0x73CC2B9335792184ull, 0x0000000000000000ull, 0x7D6463BCA1312A35ull, 2, 26, 14 },  // cinematic 26 the-guitar-play-a
    { 0x4904D1FDF0AB9CD9ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 15, 15 },  // chapter 15 museum
    { 0x8CFBE7D36ACA4312ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 27, 15 },  // cinematic 27 efm-swim-flashback-intro
    { 0xDB91EBE0335BE8FCull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 28, 15 },  // cinematic 28
    { 0x2343F8A38EE98255ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 29, 15 },  // cinematic 29 efm-swim-flashback-end
    { 0xB2050FFDDBFB50E5ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 16, 16 },  // chapter 16
    { 0x0DB8B06B56699261ull, 0x0000000000000000ull, 0x7D6463BCA1312A35ull, 2, 30, 16 },  // cinematic 30 res-apologies-b
    { 0x86776F811CA45FB3ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 14, 16 },  // encounter 14 res-stores-dog-tut-street-patrol
    { 0x104A91445330BD3Eull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 15, 16 },  // encounter 15 rescue-jesse-res-neighborhood-fight-houses
    { 0x7E962515B74FB939ull, 0x0000000000000000ull, 0x7EC31211AC7C4D4Full, 2, 31, 16 },  // cinematic 31 res-jesse-reunite
    { 0xC0DEB9A575C3D91Full, 0x0000000000000000ull, 0x7EC31211AC7C4D4Full, 2, 32, 16 },  // cinematic 32 res-escape-post-crash
    { 0xC31E8CE2A8E02B24ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 17, 17 },  // chapter 17
    { 0xC31E8CE2A8E02B24ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 33, 17 },  // cinematic 33 efp-tommy-puts-in-a-good-word
    { 0xDFD9BCCE696E4AB4ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 34, 17 },  // cinematic 34 efp-you-need-new-strings
    { 0x4754550F8C8F3B59ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 16, 17 },  // encounter 16 ellie-flashback-patrol-efp-motel-lobby-fight
    { 0x60A16B5F8B3A9208ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 17, 17 },  // encounter 17 ellie-flashback-patrol-efp-bloater-fight
    { 0xFA199FEBBC66FBA4ull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 35, 17 },  // cinematic 35
    { 0x0CE3E5875DF23228ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 18, 18 },  // chapter 18
    { 0x0CE3E5875DF23228ull, 0x0000000000000000ull, 0x7EC31211AC7C4D4Full, 2, 36, 18 },  // cinematic 36
    { 0x7743ED6539FB4195ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 18, 18 },  // encounter 18 nor-stalker-intro-office-fight
    { 0xCEB47B847CD398CEull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 19, 18 },  // encounter 19 nor-scar-intro
    { 0x6B96E695D3D70D18ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 20, 18 },  // encounter 20 nor-scar-forest-combat
    { 0x810AED9CD98C992Bull, 0x0000000000000000ull, 0x35F9CF8FBC08815Bull, 2, 37, 18 },  // cinematic 37 nor-hospital-approach-interrogation
    { 0xBD4B564A1300B8EDull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 21, 18 },  // encounter 21 find-nora-nor-infiltrate-hospital
    { 0xD69D863D9B96007Full, 0x0000000000000000ull, 0x35F9CF8FBC08815Bull, 2, 38, 18 },  // cinematic 38 nor-nora-confrontation
    { 0x45946A2FA65B39E8ull, 0x0000000000000000ull, 0x35F9CF8FBC08815Bull, 2, 39, 18 },  // cinematic 39
    { 0x530553DE3708658Full, 0x0000000000000000ull, 0x0000000000000000ull, 1, 22, 18 },  // encounter 22 nor-spore-basement-fight-start
    { 0x17A9462DF48014BCull, 0x0000000000000000ull, 0x35F9CF8FBC08815Bull, 2, 40, 18 },  // cinematic 40 nor-torture-nora
    { 0x8D7C494579580EF6ull, 0x0000000000000000ull, 0x35F9CF8FBC08815Bull, 2, 41, 18 },  // cinematic 41 efu-post-nora-a
    { 0x65B299EE2A233E6Aull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 19, 19 },  // chapter 19 hospital
    { 0x3959D75C9F54E4ADull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 42, 19 },  // cinematic 42 efu-ultimatum-flashback
    { 0x35485E118FD831A2ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 20, 20 },  // chapter 20
    { 0x22691C6C4892B9B3ull, 0x0000000000000000ull, 0x35F9CF8FBC08815Bull, 2, 43, 20 },  // cinematic 43
    { 0xDB6FA65E3B65F9EDull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 23, 20 },  // encounter 23 flooded-city-flo-into-the-city-tunnel-militia-fight
    { 0x2D6CF1DAE0A7DD4Full, 0x0000000000000000ull, 0x0000000000000000ull, 1, 24, 20 },  // encounter 24 flooded-city-flo-flooded-street-militia-fight
    { 0xB8F770880BBC3533ull, 0x0000000000000000ull, 0x00DA98A22BD8FB10ull, 2, 44, 20 },  // cinematic 44 flo-see-boat
    { 0x673A9BD47A1C4E21ull, 0x0000000000000000ull, 0x00DA98A22BD8FB10ull, 2, 45, 20 },  // cinematic 45 flo-aquarium-plans
    { 0x4BDA614D5C11283Full, 0x0000000000000000ull, 0x0000000000000000ull, 1, 25, 20 },  // encounter 25 flo-get-boat-mall-infiltration
    { 0xF54C8F5E30BCCBDFull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 21, 21 },  // chapter 21 flooded-city
    { 0x729670BDCE98D186ull, 0xA26B9127B85E9EF3ull, 0x0000000000000000ull, 1, 26, 21 },  // encounter 26 flo-boat-explore-downtown scar-fight-pre-ambush-bank
    { 0x5227E0C7523EE1E5ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 27, 21 },  // encounter 27 flo-boat-explore-arcade-bloater-fight
    { 0xC9DBFE75B6A9990Full, 0x0000000000000000ull, 0x0000000000000000ull, 0, 22, 22 },  // chapter 22
    { 0x224C94AAC123B036ull, 0x0000000000000000ull, 0x00DA98A22BD8FB10ull, 2, 46, 22 },  // cinematic 46 faq-seeing-mel-a
    { 0x497FCB5EFF64F1F0ull, 0x0000000000000000ull, 0x00DA98A22BD8FB10ull, 2, 47, 22 },  // cinematic 47 amb-tommy-tries-to-convince-b
    { 0xFEAC56AAEBE2C8CAull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 23, 23 },  // chapter 23
    { 0xFEAC56AAEBE2C8CAull, 0x0000000000000000ull, 0x8929C5C4E6E177A3ull, 2, 48, 23 },  // cinematic 48 afd-abby-nature-alone
    { 0x026E23FF110AE549ull, 0x0000000000000000ull, 0x8929C5C4E6E177A3ull, 2, 49, 23 },  // cinematic 49 afd-meet-dad
    { 0x01295BC722268A1Cull, 0x0000000000000000ull, 0x8929C5C4E6E177A3ull, 2, 50, 23 },  // cinematic 50 afd-discover-zebra
    { 0xA40CF211181B786Cull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 51, 23 },  // cinematic 51 afd-marlene-argument
    { 0x24553FD32030EC70ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 52, 23 },  // cinematic 52 afd-find-body
    { 0x9BA26C72600C54C0ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 53, 23 },  // cinematic 53 afd-jackson-reprise
    { 0x98157112CF8D1C9Aull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 24, 24 },  // chapter 24
    { 0x98157112CF8D1C9Aull, 0x0000000000000000ull, 0x8929C5C4E6E177A3ull, 2, 54, 24 },  // cinematic 54 fob-isaac-assignment
    { 0xCCB2FA2E7C963CF1ull, 0x0000000000000000ull, 0x8929C5C4E6E177A3ull, 2, 55, 24 },  // cinematic 55 fob-mel-arrival
    { 0x1A215AC590B29C0Aull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 25, 25 },  // chapter 25
    { 0x472AE06081212E7Eull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 28, 25 },  // encounter 28 forward-base-fob-on-foot-store-appliances
    { 0xFFE6FF17A019E430ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 29, 25 },  // encounter 29 forward-base-fob-on-foot-trains-combat
    { 0x78A2659F352F8566ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 26, 26 },  // chapter 26 forward-base
    { 0x78A2659F352F8566ull, 0x0000000000000000ull, 0x455CA65CF1AAA4F6ull, 2, 56, 26 },  // cinematic 56 fob-arrive-at-base
    { 0x22C2BA3605332D93ull, 0x0000000000000000ull, 0x455CA65CF1AAA4F6ull, 2, 57, 26 },  // cinematic 57 fob-forward-base-nora-treating-mel
    { 0xD8EE122B93A79D11ull, 0x0000000000000000ull, 0x455CA65CF1AAA4F6ull, 2, 58, 26 },  // cinematic 58 fob-forward-base-nora-morgue
    { 0xE850572153D6F4E4ull, 0x0000000000000000ull, 0x455CA65CF1AAA4F6ull, 2, 59, 26 },  // cinematic 59 fob-isaacs-refusal
    { 0x6FC228715DE54DE1ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 27, 27 },  // chapter 27
    { 0x6FC228715DE54DE1ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 60, 27 },  // cinematic 60
    { 0x8DB7BBD708AF836Aull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 61, 27 },  // cinematic 61 fob-aquarium-flashback-1-explore
    { 0x0AFC44725E2BAEBAull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 62, 27 },  // cinematic 62 fob-aquarium-flashback-1-outro
    { 0x8B8CB323627F8C57ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 28, 28 },  // chapter 28
    { 0x2C3AF7B001E9CED2ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 30, 28 },  // encounter 30 forward-base-fob-hostile-territory-sniper
    { 0x9E6528FDB9A9EE21ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 31, 28 },  // encounter 31 forward-base-fob-hostile-territory-scars
    { 0xFCA39AD23E285992ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 29, 29 },  // chapter 29
    { 0xFCA39AD23E285992ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 63, 29 },  // cinematic 63 ski-aquarium-flashback-intro
    { 0x64EA4F9F887740EDull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 64, 29 },  // cinematic 64 ski-aquarium-flashback-cafe
    { 0xCDA33C163F677D62ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 30, 30 },  // chapter 30 forest
    { 0xCDA33C163F677D62ull, 0x0000000000000000ull, 0x8929C5C4E6E177A3ull, 2, 65, 30 },  // cinematic 65 ski-scar-hanging
    { 0x22A92EFA7C46ABCFull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 32, 30 },  // encounter 32 ski-protecting-kids
    { 0xDA79745D3CCC844Full, 0x0000000000000000ull, 0x0000000000000000ull, 1, 33, 30 },  // encounter 33 ski-forest-restaurant-defend-wave-one
    { 0x295EAB4AAD56A1D9ull, 0x0000000000000000ull, 0x892F5D831D85B8B6ull, 2, 66, 30 },  // cinematic 66 ski-safe-house-intro
    { 0x197C06FF68B07242ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 31, 31 },  // chapter 31 saving-kids-ski-coastal-explore-start
    { 0xBD95CD880958BEFEull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 34, 31 },  // encounter 34 saving-kids-ski-coastal-explore-yard
    { 0x8A4CE8D929E15BCBull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 35, 31 },  // encounter 35 ski-coastal-explore-boat-mid
    { 0x4704EAEDF0D61C89ull, 0x0000000000000000ull, 0x66725181E0B5C55Dull, 2, 67, 31 },  // cinematic 67 ski-aquarium-finding-owen
    { 0xC1F77CF8D1F9C94Cull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 32, 32 },  // chapter 32
    { 0xC1F77CF8D1F9C94Cull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 68, 32 },  // cinematic 68 ski-aquarium-cant-sleep
    { 0xF2EA1676ED0B91E0ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 36, 32 },  // encounter 36 saving-kids-ski-hunting-party
    { 0xB846A9A00D2A11E0ull, 0x0000000000000000ull, 0x66725181E0B5C55Dull, 2, 69, 32 },  // cinematic 69 ski-safe-house-outro
    { 0x44BFBC90718EF89Eull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 33, 33 },  // chapter 33
    { 0x44BFBC90718EF89Eull, 0x0000000000000000ull, 0x66725181E0B5C55Dull, 2, 70, 33 },  // cinematic 70 med-aquarium-mel-b
    { 0xC8C49C73929D0C3Aull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 37, 33 },  // encounter 37 med-flooded-street-infected-fight
    { 0x595B38712F2ECD99ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 38, 33 },  // encounter 38 medicine-med-rooftop-fight
    { 0xF9F838470C7B0279ull, 0x0000000000000000ull, 0x4532F8CDB7F8ED10ull, 2, 71, 33 },  // cinematic 71 med-pool-crash
    { 0xC7B2315AFB73DE92ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 34, 34 },  // chapter 34 medicine-med-infected-building-gym
    { 0x12B6FB3CE10F6416ull, 0x0000000000000000ull, 0x4532F8CDB7F8ED10ull, 2, 72, 34 },  // cinematic 72 med-hotel-look-for-gasmask-intro
    { 0x4BD797F74C612853ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 39, 34 },  // encounter 39 med-infected-building-return-to-lev
    { 0x88EB028A6FEB7208ull, 0x0000000000000000ull, 0x3A9F1EF4123DE1DFull, 2, 73, 34 },  // cinematic 73 med-hotel-look-for-gasmask-found
    { 0x961872E5F28E4682ull, 0x9860DF938755EF5Eull, 0x0000000000000000ull, 1, 40, 34 },  // encounter 40 med-infected-building-corridor-fight inside-hive
    { 0xE56624DDBA893B83ull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 74, 34 },  // cinematic 74 med-hospital-arrival
    { 0x1DCBD9525CE91D4Bull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 75, 34 },  // cinematic 75
    { 0x27E134EA48B69DCFull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 35, 35 },  // chapter 35
    { 0x27E134EA48B69DCFull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 76, 35 },  // cinematic 76
    { 0x0AB48AA68C1B87ABull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 41, 35 },  // encounter 41 med-hospital-basement-ratking-basement-fight
    { 0xF8D477C59032DFF1ull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 77, 35 },  // cinematic 77 med-hospital-escape
    { 0xADB551A883274222ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 36, 36 },  // chapter 36
    { 0xADB551A883274222ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 78, 36 },  // cinematic 78
    { 0xE110BB565C6732AEull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 79, 36 },  // cinematic 79 amp-dont-come
    { 0x90F8F7B4482AC2A1ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 80, 36 },  // cinematic 80 amp-yara-walk-balcony
    { 0x36B522E6A9D390CEull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 81, 36 },  // cinematic 81
    { 0xE0C5C4659321CF75ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 37, 37 },  // chapter 37
    { 0xE0C5C4659321CF75ull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 82, 37 },  // cinematic 82 sle-marina-approach
    { 0xDBC78F7687457614ull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 83, 37 },  // cinematic 83 sle-marina-leave-yara
    { 0xEEF8AE05DBC2C2E8ull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 84, 37 },  // cinematic 84 sle-manny-tackle-rescue
    { 0xB8F14A54D60D993Bull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 85, 37 },  // cinematic 85 sle-tommy-winning
    { 0x5B2ADDDC1332C15Eull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 38, 38 },  // chapter 38 island
    { 0x5B2ADDDC1332C15Eull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 86, 38 },  // cinematic 86 sle-boating
    { 0xAB9FB5C01DFFE42Dull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 42, 38 },  // encounter 42 save-lev-sle-scar-island-logging-camp
    { 0x0C370EDB4E1D51A7ull, 0x0365AD9B569199B8ull, 0x0000000000000000ull, 1, 43, 38 },  // encounter 43 save-lev-sle-farmland-passing-troops farmland
    { 0x6BC28A326FCBD6B3ull, 0x0000000000000000ull, 0x806A77E3AD14C065ull, 2, 87, 38 },  // cinematic 87 sle-finding-lev
    { 0x1F0498BB19CA10FBull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 39, 39 },  // chapter 39 abby-fights-militia-afm-escape-exit-home
    { 0x8E732918F9B21E43ull, 0x0000000000000000ull, 0x806A77E3AD14C065ull, 2, 88, 39 },  // cinematic 88 afm-facing-militia
    { 0x17696B08A78EE2D8ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 44, 39 },  // encounter 44 abby-fights-militia-afm-brewery-combat
    { 0xFFB038DD176EF1D8ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 45, 39 },  // encounter 45 abby-fights-militia-afm-overpass-cavalry-combat
    { 0x04E9F08FF94256F3ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 46, 39 },  // encounter 46 afm-burning-village-arrive
    { 0x6C23546547A6B44Bull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 47, 39 },  // encounter 47 abby-fights-militia-afm-burning-village-save-lev
    { 0xB410D1F55208D44Dull, 0x0000000000000000ull, 0xD3E3C5244B5C2380ull, 2, 89, 39 },  // cinematic 89 afm-aquarium-return-a
    { 0x839E6076A254EB43ull, 0x0000000000000000ull, 0xD3E3C5244B5C2380ull, 2, 90, 39 },  // cinematic 90 afm-aquarium-finding-alice
    { 0xB0ECAA2CEFEFBBE0ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 40, 40 },  // chapter 40
    { 0x0189CEC70BB9C465ull, 0x0000000000000000ull, 0xD3E3C5244B5C2380ull, 2, 91, 40 },  // cinematic 91 aef-standoff
    { 0x053212315693C881ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 48, 40 },  // encounter 48 aef-fight-ellie-chase
    { 0x2AF2913D2CD7C49Aull, 0x0000000000000000ull, 0x722FC0229EC4193Bull, 2, 92, 40 },  // cinematic 92 abby-ellie-fight-aef-theater-wrap-up
    { 0xFB03235CFE8C9629ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 41, 41 },  // chapter 41 farm-far-explore-intro-exterior-igc
    { 0x1BDDAE049A9C8511ull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 93, 41 },  // cinematic 93 far-barn
    { 0xABAF1E04060F36CEull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 94, 41 },  // cinematic 94 far-tommy
    { 0x143E8D9B4A212AFBull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 95, 41 },  // cinematic 95 far-first-kiss
    { 0x00532087B0274CA6ull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 96, 41 },  // cinematic 96 far-farm-outro
    { 0xEBE6C2BA6D956A9Aull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 42, 42 },  // chapter 42 santa-barbara-san-outpost-suburbs-enter
    { 0xEBE6C2BA6D956A9Aull, 0x0000000000000000ull, 0x722FC0229EC4193Bull, 2, 97, 42 },  // cinematic 97 santa-barbara-san-outpost-suburbs-enter
    { 0x97F830D242A17F24ull, 0x0000000000000000ull, 0x722FC0229EC4193Bull, 2, 98, 42 },  // cinematic 98 san-outpost-firefly-radio
    { 0x59EFF015D383D854ull, 0x0000000000000000ull, 0x722FC0229EC4193Bull, 2, 99, 42 },  // cinematic 99
    { 0xB4DBCBE7710FBC32ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 43, 43 },  // chapter 43
    { 0xB4DBCBE7710FBC32ull, 0x0000000000000000ull, 0x00DA98A22BD8FB10ull, 2, 100, 43 },  // cinematic 100 san-found-abby-boat
    { 0x5216D028276DC4AEull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 49, 43 },  // encounter 49 santa-barbara-san-infected-wilds-upper-fight
    { 0x4B613DD5803F874Bull, 0x0000000000000000ull, 0x09C8217DEBBAE0B8ull, 2, 101, 43 },  // cinematic 101 san-snared
    { 0x22D8F292DE01ED6Full, 0x0000000000000000ull, 0x0000000000000000ull, 0, 44, 44 },  // chapter 44 resort
    { 0x5BFD60887F4276A0ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 50, 44 },  // encounter 50 santa-barbara-san-streets-lower-state
    { 0xFAC28606C1965869ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 51, 44 },  // encounter 51 santa-barbara-san-streets-resort-farm
    { 0x975C4137B4825DE5ull, 0x0000000000000000ull, 0x80F1A228532A9BB7ull, 2, 102, 44 },  // cinematic 102 san-free-slaves
    { 0xD072C4CEF3F74073ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 45, 45 },  // chapter 45 beach
    { 0xB2FE01AC8B20E51Dull, 0x0000000000000000ull, 0x80F1A228532A9BB7ull, 2, 103, 45 },  // cinematic 103 san-free-abby
    { 0xD48E563DC3DCEE48ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 52, 45 },  // encounter 52 san-free-abby-fight
    { 0xD48E563DC3DCEE48ull, 0x0000000000000000ull, 0x80F1A228532A9BB7ull, 2, 104, 45 },  // cinematic 104 san-free-abby-fight
    { 0xA7303E4137B5F095ull, 0x0000000000000000ull, 0x80F1A228532A9BB7ull, 2, 105, 45 },  // cinematic 105 santa-barbara-san-abby-boats-away
    { 0xB7BD19B01A819C23ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 46, 46 },  // chapter 46 epilogue
    { 0x21D5C58DF142B4F6ull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 106, 46 },  // cinematic 106 epi-guitar-fail-a
};

static const SelectPoint partTwoChronologicalStoryPoints[] = {
    { 0xFEAC56AAEBE2C8CAull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 1, 1 },  // chapter 1
    { 0xFEAC56AAEBE2C8CAull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 1, 1 },  // cinematic 1 afd-abby-nature-alone
    { 0x026E23FF110AE549ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 2, 1 },  // cinematic 2 afd-meet-dad
    { 0x01295BC722268A1Cull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 3, 1 },  // cinematic 3 afd-discover-zebra
    { 0xA40CF211181B786Cull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 4, 1 },  // cinematic 4 afd-marlene-argument
    { 0x24553FD32030EC70ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 5, 1 },  // cinematic 5 afd-find-body
    { 0x797EA53EACB59CDDull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 2, 2 },  // chapter 2 prologue
    { 0x797EA53EACB59CDDull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 6, 2 },  // cinematic 6
    { 0x104F8CB5820234FCull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 7, 2 },  // cinematic 7 efg-prologue-jackson-gate
    { 0xFA6B59972119DBAFull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 8, 2 },  // cinematic 8 efg-guitar-flashback
    { 0x4904D1FDF0AB9CD9ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 3, 3 },  // chapter 3 museum
    { 0x4904D1FDF0AB9CD9ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 9, 3 },  // cinematic 9 efm-camp-guitar
    { 0x8CFBE7D36ACA4312ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 10, 3 },  // cinematic 10 efm-swim-flashback-intro
    { 0xDB91EBE0335BE8FCull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 11, 3 },  // cinematic 11
    { 0x2343F8A38EE98255ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 12, 3 },  // cinematic 12 efm-swim-flashback-end
    { 0x6FC228715DE54DE1ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 4, 4 },  // chapter 4
    { 0x6FC228715DE54DE1ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 13, 4 },  // cinematic 13
    { 0x8DB7BBD708AF836Aull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 14, 4 },  // cinematic 14 fob-aquarium-flashback-1-explore
    { 0x0AFC44725E2BAEBAull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 15, 4 },  // cinematic 15 fob-aquarium-flashback-1-outro
    { 0xC31E8CE2A8E02B24ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 5, 5 },  // chapter 5
    { 0xC31E8CE2A8E02B24ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 16, 5 },  // cinematic 16 efp-tommy-puts-in-a-good-word
    { 0xDFD9BCCE696E4AB4ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 17, 5 },  // cinematic 17 efp-you-need-new-strings
    { 0x4754550F8C8F3B59ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 1, 5 },  // encounter 1 ellie-flashback-patrol-efp-motel-lobby-fight
    { 0x60A16B5F8B3A9208ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 2, 5 },  // encounter 2 ellie-flashback-patrol-efp-bloater-fight
    { 0xFA199FEBBC66FBA4ull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 18, 5 },  // cinematic 18
    { 0x65B299EE2A233E6Aull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 6, 6 },  // chapter 6 hospital
    { 0x3959D75C9F54E4ADull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 19, 6 },  // cinematic 19 efu-ultimatum-flashback
    { 0xFCA39AD23E285992ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 7, 7 },  // chapter 7
    { 0xFCA39AD23E285992ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 20, 7 },  // cinematic 20 ski-aquarium-flashback-intro
    { 0x64EA4F9F887740EDull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 21, 7 },  // cinematic 21 ski-aquarium-flashback-cafe
    { 0x143E8D9B4A212AFBull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 8, 8 },  // chapter 8
    { 0x143E8D9B4A212AFBull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 22, 8 },  // cinematic 22 far-first-kiss
    { 0x6A627E1999D46D4Aull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 23, 8 },  // cinematic 23 epi-reconciliation
    { 0x512BC80540F80E35ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 24, 8 },  // cinematic 24 pat-ellie-at-home
    { 0x79C41045B14B8FB4ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 25, 8 },  // cinematic 25 pat-seth-apology
    { 0x36EFB4526A7F847Bull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 26, 8 },  // cinematic 26 pat-dina-the-next-day
    { 0x0E475AC29B22677Cull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 27, 8 },  // cinematic 27 patrol-jackson-pat-jackson-assignments
    { 0xB2E06E966BB89C7Eull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 9, 9 },  // chapter 9 overlook
    { 0xB2E06E966BB89C7Eull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 28, 9 },  // cinematic 28 tracking-tra-waking-up
    { 0x9D138A174F8F1ABDull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 29, 9 },  // cinematic 29 tracking-tra-we-should-turn-back
    { 0x6CF5A1A9A8DE752Eull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 10, 10 },  // chapter 10 patrol
    { 0xB24C9316242A5412ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 3, 10 },  // encounter 3 patrol-pat-supermarket-mixed-combat
    { 0xB0A7178819A851EBull, 0x0000000000000000ull, 0xCE76D64B3EA7098Aull, 2, 30, 10 },  // cinematic 30 pat-grow-building-hang
    { 0x713F1FD2139763C8ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 11, 11 },  // chapter 11 swarmed
    { 0xEC95A99AD72D7537ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 31, 11 },  // cinematic 31 tra-certain-death
    { 0xC20F5AE573A1A5F6ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 4, 11 },  // encounter 4 tra-horde-joel-tommy-escape
    { 0xC0DDAC005BD7847Dull, 0x0000000000000000ull, 0x8929C5C4E6E177A3ull, 2, 32, 11 },  // cinematic 32 tra-escape-plan-argument
    { 0x34CE6993DFB5683Dull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 12, 12 },  // chapter 12 chalet
    { 0x34CE6993DFB5683Dull, 0x0000000000000000ull, 0xCE76D64B3EA7098Aull, 2, 33, 12 },  // cinematic 33 patrol-chalet-pat-grow-building-jesse
    { 0xD4039F9D8B81AA7Bull, 0x0000000000000000ull, 0x8929C5C4E6E177A3ull, 2, 34, 12 },  // cinematic 34
    { 0x680F9A76D0BDB7AFull, 0x0000000000000000ull, 0xCE76D64B3EA7098Aull, 2, 35, 12 },  // cinematic 35 pat-rescue-joel-fail-a
    { 0x2E4F42DBF2847EC5ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 13, 13 },  // chapter 13
    { 0x2E4F42DBF2847EC5ull, 0x0000000000000000ull, 0xCE76D64B3EA7098Aull, 2, 36, 13 },  // cinematic 36 pat-ellie-talks-to-tommy
    { 0xEB53D9AF7A50FA2Full, 0x0000000000000000ull, 0xCE76D64B3EA7098Aull, 2, 37, 13 },  // cinematic 37 pat-marias-plea
    { 0x9BA26C72600C54C0ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 14, 14 },  // chapter 14
    { 0x9BA26C72600C54C0ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 38, 14 },  // cinematic 38 afd-jackson-reprise
    { 0x98157112CF8D1C9Aull, 0x0000000000000000ull, 0x8929C5C4E6E177A3ull, 2, 39, 14 },  // cinematic 39 fob-isaac-assignment
    { 0xCCB2FA2E7C963CF1ull, 0x0000000000000000ull, 0x8929C5C4E6E177A3ull, 2, 40, 14 },  // cinematic 40 fob-mel-arrival
    { 0x1A215AC590B29C0Aull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 15, 15 },  // chapter 15
    { 0x472AE06081212E7Eull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 5, 15 },  // encounter 5 forward-base-fob-on-foot-store-appliances
    { 0xFFE6FF17A019E430ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 6, 15 },  // encounter 6 forward-base-fob-on-foot-trains-combat
    { 0x0AFF036692BC0556ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 16, 16 },  // chapter 16 gate
    { 0x403C78D7F274AEBBull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 17, 17 },  // chapter 17 downtown
    { 0x3CE84DDCECB36625ull, 0xECE7EB47E1985B50ull, 0x0000000000000000ull, 1, 7, 17 },  // encounter 7 seattle-arrival-sea-hub-explore sanctuary-infected
    { 0x3CE84DDCECB36625ull, 0x1A7A178FE8605E9Dull, 0x0000000000000000ull, 1, 8, 17 },  // encounter 8 seattle-arrival-sea-hub-explore courthouse-entry
    { 0x3CE84DDCECB36625ull, 0xCD5D4F9B20C2BB53ull, 0x0000000000000000ull, 1, 9, 17 },  // encounter 9 seattle-arrival-sea-hub-explore courthouse-fight
    { 0x3CE84DDCECB36625ull, 0x62E441FB943A0C76ull, 0x0000000000000000ull, 1, 10, 17 },  // encounter 10 seattle-arrival-sea-hub-explore bank-lobby
    { 0x3CE84DDCECB36625ull, 0xD9FB5CD03E0B0F2Cull, 0x0000000000000000ull, 1, 11, 17 },  // encounter 11 seattle-arrival-sea-hub-explore hotel-courtyard-fight
    { 0x3CE84DDCECB36625ull, 0xD8BE7977C12465D8ull, 0x0000000000000000ull, 2, 41, 17 },  // cinematic 41 seattle-arrival-sea-hub-explore guitar-cute-beat
    { 0x3CE84DDCECB36625ull, 0x8974C3F1E6EFD788ull, 0x0000000000000000ull, 2, 42, 17 },  // cinematic 42 seattle-arrival-sea-hub-explore sea-wlf-torture
    { 0x78A2659F352F8566ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 18, 18 },  // chapter 18 forward-base
    { 0x78A2659F352F8566ull, 0x0000000000000000ull, 0x455CA65CF1AAA4F6ull, 2, 43, 18 },  // cinematic 43 fob-arrive-at-base
    { 0x22C2BA3605332D93ull, 0x0000000000000000ull, 0x455CA65CF1AAA4F6ull, 2, 44, 18 },  // cinematic 44 fob-forward-base-nora-treating-mel
    { 0xD8EE122B93A79D11ull, 0x0000000000000000ull, 0x455CA65CF1AAA4F6ull, 2, 45, 18 },  // cinematic 45 fob-forward-base-nora-morgue
    { 0xE850572153D6F4E4ull, 0x0000000000000000ull, 0x455CA65CF1AAA4F6ull, 2, 46, 18 },  // cinematic 46 fob-isaacs-refusal
    { 0x1D24D798BF6D6307ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 19, 19 },  // chapter 19
    { 0x1D24D798BF6D6307ull, 0x0000000000000000ull, 0xAC83FCE486BE9B93ull, 2, 47, 19 },  // cinematic 47 joe-school-interrogation
    { 0x5637A2F84B28C39Eull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 12, 19 },  // encounter 12 jordan-escape-joe-school-fight
    { 0x856BC0EACE26BB15ull, 0x0000000000000000ull, 0x444C5C9FBE229EE1ull, 2, 48, 19 },  // cinematic 48 joe-school-evidence
    { 0x29B1396B76AD97DFull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 20, 20 },  // chapter 20 watchtower-wat-explore-start
    { 0x63E53B8A2C809F5Bull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 13, 20 },  // encounter 13 wat-explore-capitol-hill
    { 0xFCC9E72B5A14F26Cull, 0x0000000000000000ull, 0xFF98B6B5B1FCE7E4ull, 2, 49, 20 },  // cinematic 49 wat-find-horse
    { 0x848DBB9F54530ED7ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 21, 21 },  // chapter 21 watchtower-wat-watchtower-approach-start
    { 0x138452F2B5519189ull, 0x0000000000000000ull, 0xFF98B6B5B1FCE7E4ull, 2, 50, 21 },  // cinematic 50 wat-find-leah
    { 0x1957F783CCD9F6E5ull, 0xEC9990D67F4BA1D4ull, 0x0000000000000000ull, 1, 14, 21 },  // encounter 14 watchtower-wat-watchtower-escape studio-intro
    { 0x5907F557D6D5D728ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 22, 22 },  // chapter 22 watchtower-wat-infected-tunnels-escape-tunnel
    { 0x1CE169699A9A246Full, 0x0000000000000000ull, 0x0000000000000000ull, 1, 15, 22 },  // encounter 15 watchtower-wat-infected-tunnels-station-fight
    { 0x56D8AB7F55DA3524ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 16, 22 },  // encounter 16 wat-infected-tunnels-shambler-intro-fight
    { 0x891A81D21F1E19B7ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 17, 22 },  // encounter 17 watchtower-wat-infected-tunnels-shambler-fight
    { 0x25B7B60DC733399Full, 0x0000000000000000ull, 0x7D6463BCA1312A35ull, 2, 51, 22 },  // cinematic 51 wat-seattle-tunnels
    { 0xF169ED049307167Cull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 23, 23 },  // chapter 23 theater
    { 0xF169ED049307167Cull, 0x0000000000000000ull, 0x7D6463BCA1312A35ull, 2, 52, 23 },  // cinematic 52 the-theater-arrival
    { 0x8B8CB323627F8C57ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 24, 24 },  // chapter 24
    { 0x2C3AF7B001E9CED2ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 18, 24 },  // encounter 18 forward-base-fob-hostile-territory-sniper
    { 0x9E6528FDB9A9EE21ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 19, 24 },  // encounter 19 forward-base-fob-hostile-territory-scars
    { 0xCDA33C163F677D62ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 25, 25 },  // chapter 25 forest
    { 0xCDA33C163F677D62ull, 0x0000000000000000ull, 0x8929C5C4E6E177A3ull, 2, 53, 25 },  // cinematic 53 ski-scar-hanging
    { 0x22A92EFA7C46ABCFull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 20, 25 },  // encounter 20 ski-protecting-kids
    { 0xDA79745D3CCC844Full, 0x0000000000000000ull, 0x0000000000000000ull, 1, 21, 25 },  // encounter 21 ski-forest-restaurant-defend-wave-one
    { 0x295EAB4AAD56A1D9ull, 0x0000000000000000ull, 0x892F5D831D85B8B6ull, 2, 54, 25 },  // cinematic 54 ski-safe-house-intro
    { 0x197C06FF68B07242ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 26, 26 },  // chapter 26 saving-kids-ski-coastal-explore-start
    { 0xBD95CD880958BEFEull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 22, 26 },  // encounter 22 saving-kids-ski-coastal-explore-yard
    { 0x8A4CE8D929E15BCBull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 23, 26 },  // encounter 23 ski-coastal-explore-boat-mid
    { 0x4704EAEDF0D61C89ull, 0x0000000000000000ull, 0x66725181E0B5C55Dull, 2, 55, 26 },  // cinematic 55 ski-aquarium-finding-owen
    { 0xC1F77CF8D1F9C94Cull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 27, 27 },  // chapter 27
    { 0xC1F77CF8D1F9C94Cull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 56, 27 },  // cinematic 56 ski-aquarium-cant-sleep
    { 0xF2EA1676ED0B91E0ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 24, 27 },  // encounter 24 saving-kids-ski-hunting-party
    { 0xB846A9A00D2A11E0ull, 0x0000000000000000ull, 0x66725181E0B5C55Dull, 2, 57, 27 },  // cinematic 57 ski-safe-house-outro
    { 0xB2050FFDDBFB50E5ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 28, 28 },  // chapter 28
    { 0x0DB8B06B56699261ull, 0x0000000000000000ull, 0x7D6463BCA1312A35ull, 2, 58, 28 },  // cinematic 58 res-apologies-b
    { 0x86776F811CA45FB3ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 25, 28 },  // encounter 25 res-stores-dog-tut-street-patrol
    { 0x104A91445330BD3Eull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 26, 28 },  // encounter 26 rescue-jesse-res-neighborhood-fight-houses
    { 0x7E962515B74FB939ull, 0x0000000000000000ull, 0x7EC31211AC7C4D4Full, 2, 59, 28 },  // cinematic 59 res-jesse-reunite
    { 0x44BFBC90718EF89Eull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 29, 29 },  // chapter 29
    { 0x44BFBC90718EF89Eull, 0x0000000000000000ull, 0x66725181E0B5C55Dull, 2, 60, 29 },  // cinematic 60 med-aquarium-mel-b
    { 0xC8C49C73929D0C3Aull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 27, 29 },  // encounter 27 med-flooded-street-infected-fight
    { 0x595B38712F2ECD99ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 28, 29 },  // encounter 28 medicine-med-rooftop-fight
    { 0xF9F838470C7B0279ull, 0x0000000000000000ull, 0x4532F8CDB7F8ED10ull, 2, 61, 29 },  // cinematic 61 med-pool-crash
    { 0xC7B2315AFB73DE92ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 30, 30 },  // chapter 30 medicine-med-infected-building-gym
    { 0x12B6FB3CE10F6416ull, 0x0000000000000000ull, 0x4532F8CDB7F8ED10ull, 2, 62, 30 },  // cinematic 62 med-hotel-look-for-gasmask-intro
    { 0x4BD797F74C612853ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 29, 30 },  // encounter 29 med-infected-building-return-to-lev
    { 0x88EB028A6FEB7208ull, 0x0000000000000000ull, 0x3A9F1EF4123DE1DFull, 2, 63, 30 },  // cinematic 63 med-hotel-look-for-gasmask-found
    { 0x961872E5F28E4682ull, 0x9860DF938755EF5Eull, 0x0000000000000000ull, 1, 30, 30 },  // encounter 30 med-infected-building-corridor-fight inside-hive
    { 0xE56624DDBA893B83ull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 64, 30 },  // cinematic 64 med-hospital-arrival
    { 0x1DCBD9525CE91D4Bull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 65, 30 },  // cinematic 65
    { 0xAAA3F35C541FA380ull, 0x0000000000000000ull, 0x7EC31211AC7C4D4Full, 2, 66, 30 },  // cinematic 66
    { 0x27E134EA48B69DCFull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 31, 31 },  // chapter 31
    { 0x27E134EA48B69DCFull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 67, 31 },  // cinematic 67
    { 0x0AB48AA68C1B87ABull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 31, 31 },  // encounter 31 med-hospital-basement-ratking-basement-fight
    { 0xF8D477C59032DFF1ull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 68, 31 },  // cinematic 68 med-hospital-escape
    { 0x0CE3E5875DF23228ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 32, 32 },  // chapter 32
    { 0x0CE3E5875DF23228ull, 0x0000000000000000ull, 0x7EC31211AC7C4D4Full, 2, 69, 32 },  // cinematic 69
    { 0x7743ED6539FB4195ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 32, 32 },  // encounter 32 nor-stalker-intro-office-fight
    { 0xCEB47B847CD398CEull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 33, 32 },  // encounter 33 nor-scar-intro
    { 0x6B96E695D3D70D18ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 34, 32 },  // encounter 34 nor-scar-forest-combat
    { 0x810AED9CD98C992Bull, 0x0000000000000000ull, 0x35F9CF8FBC08815Bull, 2, 70, 32 },  // cinematic 70 nor-hospital-approach-interrogation
    { 0xBD4B564A1300B8EDull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 35, 32 },  // encounter 35 find-nora-nor-infiltrate-hospital
    { 0xD69D863D9B96007Full, 0x0000000000000000ull, 0x35F9CF8FBC08815Bull, 2, 71, 32 },  // cinematic 71 nor-nora-confrontation
    { 0x45946A2FA65B39E8ull, 0x0000000000000000ull, 0x35F9CF8FBC08815Bull, 2, 72, 32 },  // cinematic 72
    { 0x530553DE3708658Full, 0x0000000000000000ull, 0x0000000000000000ull, 1, 36, 32 },  // encounter 36 nor-spore-basement-fight-start
    { 0x17A9462DF48014BCull, 0x0000000000000000ull, 0x35F9CF8FBC08815Bull, 2, 73, 32 },  // cinematic 73 nor-torture-nora
    { 0xADB551A883274222ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 33, 33 },  // chapter 33
    { 0xADB551A883274222ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 74, 33 },  // cinematic 74
    { 0x8D7C494579580EF6ull, 0x0000000000000000ull, 0x35F9CF8FBC08815Bull, 2, 75, 33 },  // cinematic 75 efu-post-nora-a
    { 0xE110BB565C6732AEull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 76, 33 },  // cinematic 76 amp-dont-come
    { 0x90F8F7B4482AC2A1ull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 77, 33 },  // cinematic 77 amp-yara-walk-balcony
    { 0x36B522E6A9D390CEull, 0x0000000000000000ull, 0x0000000000000000ull, 2, 78, 33 },  // cinematic 78
    { 0xE0C5C4659321CF75ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 34, 34 },  // chapter 34
    { 0xE0C5C4659321CF75ull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 79, 34 },  // cinematic 79 sle-marina-approach
    { 0xDBC78F7687457614ull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 80, 34 },  // cinematic 80 sle-marina-leave-yara
    { 0xEEF8AE05DBC2C2E8ull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 81, 34 },  // cinematic 81 sle-manny-tackle-rescue
    { 0xB8F14A54D60D993Bull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 82, 34 },  // cinematic 82 sle-tommy-winning
    { 0x35485E118FD831A2ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 35, 35 },  // chapter 35
    { 0x22691C6C4892B9B3ull, 0x0000000000000000ull, 0x35F9CF8FBC08815Bull, 2, 83, 35 },  // cinematic 83
    { 0xDB6FA65E3B65F9EDull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 37, 35 },  // encounter 37 flooded-city-flo-into-the-city-tunnel-militia-fight
    { 0x2D6CF1DAE0A7DD4Full, 0x0000000000000000ull, 0x0000000000000000ull, 1, 38, 35 },  // encounter 38 flooded-city-flo-flooded-street-militia-fight
    { 0xB8F770880BBC3533ull, 0x0000000000000000ull, 0x00DA98A22BD8FB10ull, 2, 84, 35 },  // cinematic 84 flo-see-boat
    { 0x673A9BD47A1C4E21ull, 0x0000000000000000ull, 0x00DA98A22BD8FB10ull, 2, 85, 35 },  // cinematic 85 flo-aquarium-plans
    { 0x4BDA614D5C11283Full, 0x0000000000000000ull, 0x0000000000000000ull, 1, 39, 35 },  // encounter 39 flo-get-boat-mall-infiltration
    { 0xF54C8F5E30BCCBDFull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 36, 36 },  // chapter 36 flooded-city
    { 0x729670BDCE98D186ull, 0xA26B9127B85E9EF3ull, 0x0000000000000000ull, 1, 40, 36 },  // encounter 40 flo-boat-explore-downtown scar-fight-pre-ambush-bank
    { 0x5227E0C7523EE1E5ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 41, 36 },  // encounter 41 flo-boat-explore-arcade-bloater-fight
    { 0xC9DBFE75B6A9990Full, 0x0000000000000000ull, 0x0000000000000000ull, 0, 37, 37 },  // chapter 37
    { 0x224C94AAC123B036ull, 0x0000000000000000ull, 0x00DA98A22BD8FB10ull, 2, 86, 37 },  // cinematic 86 faq-seeing-mel-a
    { 0x5B2ADDDC1332C15Eull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 38, 38 },  // chapter 38 island
    { 0x5B2ADDDC1332C15Eull, 0x0000000000000000ull, 0x99E29A6DD3D538ADull, 2, 87, 38 },  // cinematic 87 sle-boating
    { 0xAB9FB5C01DFFE42Dull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 42, 38 },  // encounter 42 save-lev-sle-scar-island-logging-camp
    { 0x0C370EDB4E1D51A7ull, 0x0365AD9B569199B8ull, 0x0000000000000000ull, 1, 43, 38 },  // encounter 43 save-lev-sle-farmland-passing-troops farmland
    { 0x6BC28A326FCBD6B3ull, 0x0000000000000000ull, 0x806A77E3AD14C065ull, 2, 88, 38 },  // cinematic 88 sle-finding-lev
    { 0x1F0498BB19CA10FBull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 39, 39 },  // chapter 39 abby-fights-militia-afm-escape-exit-home
    { 0x8E732918F9B21E43ull, 0x0000000000000000ull, 0x806A77E3AD14C065ull, 2, 89, 39 },  // cinematic 89 afm-facing-militia
    { 0x17696B08A78EE2D8ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 44, 39 },  // encounter 44 abby-fights-militia-afm-brewery-combat
    { 0xFFB038DD176EF1D8ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 45, 39 },  // encounter 45 abby-fights-militia-afm-overpass-cavalry-combat
    { 0x04E9F08FF94256F3ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 46, 39 },  // encounter 46 afm-burning-village-arrive
    { 0x6C23546547A6B44Bull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 47, 39 },  // encounter 47 abby-fights-militia-afm-burning-village-save-lev
    { 0xB410D1F55208D44Dull, 0x0000000000000000ull, 0xD3E3C5244B5C2380ull, 2, 90, 39 },  // cinematic 90 afm-aquarium-return-a
    { 0x839E6076A254EB43ull, 0x0000000000000000ull, 0xD3E3C5244B5C2380ull, 2, 91, 39 },  // cinematic 91 afm-aquarium-finding-alice
    { 0x497FCE5EFF64F709ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 40, 40 },  // chapter 40
    { 0x497FCB5EFF64F1F0ull, 0x0000000000000000ull, 0x00DA98A22BD8FB10ull, 2, 92, 40 },  // cinematic 92 amb-tommy-tries-to-convince-b
    { 0x0189CEC70BB9C465ull, 0x0000000000000000ull, 0xD3E3C5244B5C2380ull, 2, 93, 40 },  // cinematic 93 aef-standoff
    { 0x053212315693C881ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 48, 40 },  // encounter 48 aef-fight-ellie-chase
    { 0x2AF2913D2CD7C49Aull, 0x0000000000000000ull, 0x722FC0229EC4193Bull, 2, 94, 40 },  // cinematic 94 abby-ellie-fight-aef-theater-wrap-up
    { 0xFB03235CFE8C9629ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 41, 41 },  // chapter 41 farm-far-explore-intro-exterior-igc
    { 0x1BDDAE049A9C8511ull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 95, 41 },  // cinematic 95 far-barn
    { 0xABAF1E04060F36CEull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 96, 41 },  // cinematic 96 far-tommy
    { 0x00532087B0274CA6ull, 0x0000000000000000ull, 0xD6B8131704871857ull, 2, 97, 41 },  // cinematic 97 far-farm-outro
    { 0xEBE6C2BA6D956A9Aull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 42, 42 },  // chapter 42 santa-barbara-san-outpost-suburbs-enter
    { 0xEBE6C2BA6D956A9Aull, 0x0000000000000000ull, 0x722FC0229EC4193Bull, 2, 98, 42 },  // cinematic 98 santa-barbara-san-outpost-suburbs-enter
    { 0x97F830D242A17F24ull, 0x0000000000000000ull, 0x722FC0229EC4193Bull, 2, 99, 42 },  // cinematic 99 san-outpost-firefly-radio
    { 0x59EFF015D383D854ull, 0x0000000000000000ull, 0x722FC0229EC4193Bull, 2, 100, 42 },  // cinematic 100
    { 0xB4DBCBE7710FBC32ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 43, 43 },  // chapter 43
    { 0xB4DBCBE7710FBC32ull, 0x0000000000000000ull, 0x00DA98A22BD8FB10ull, 2, 101, 43 },  // cinematic 101 san-found-abby-boat
    { 0x5216D028276DC4AEull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 49, 43 },  // encounter 49 santa-barbara-san-infected-wilds-upper-fight
    { 0x4B613DD5803F874Bull, 0x0000000000000000ull, 0x09C8217DEBBAE0B8ull, 2, 102, 43 },  // cinematic 102 san-snared
    { 0x22D8F292DE01ED6Full, 0x0000000000000000ull, 0x0000000000000000ull, 0, 44, 44 },  // chapter 44 resort
    { 0x5BFD60887F4276A0ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 50, 44 },  // encounter 50 santa-barbara-san-streets-lower-state
    { 0xFAC28606C1965869ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 51, 44 },  // encounter 51 santa-barbara-san-streets-resort-farm
    { 0x975C4137B4825DE5ull, 0x0000000000000000ull, 0x80F1A228532A9BB7ull, 2, 103, 44 },  // cinematic 103 san-free-slaves
    { 0xD072C4CEF3F74073ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 45, 45 },  // chapter 45 beach
    { 0xB2FE01AC8B20E51Dull, 0x0000000000000000ull, 0x80F1A228532A9BB7ull, 2, 104, 45 },  // cinematic 104 san-free-abby
    { 0xD48E563DC3DCEE48ull, 0x0000000000000000ull, 0x0000000000000000ull, 1, 52, 45 },  // encounter 52 san-free-abby-fight
    { 0xD48E563DC3DCEE48ull, 0x0000000000000000ull, 0x80F1A228532A9BB7ull, 2, 105, 45 },  // cinematic 105 san-free-abby-fight
    { 0xA7303E4137B5F095ull, 0x0000000000000000ull, 0x80F1A228532A9BB7ull, 2, 106, 45 },  // cinematic 106 santa-barbara-san-abby-boats-away
    { 0xB7BD19B01A819C23ull, 0x0000000000000000ull, 0x0000000000000000ull, 0, 46, 46 },  // chapter 46 epilogue
};

static const SelectStory partOneSelectStories[AGAIN_STORIES] = {
    { partOneMainStoryPoints, (int)_countof(partOneMainStoryPoints) },
    { partOneLeftBehindPoints, (int)_countof(partOneLeftBehindPoints) },
};

static const SelectStory partTwoSelectStories[AGAIN_STORIES] = {
    { partTwoMainStoryPoints, (int)_countof(partTwoMainStoryPoints) },
    { partTwoChronologicalStoryPoints, (int)_countof(partTwoChronologicalStoryPoints) },
};

static const SelectStory* global_selectStories = nullptr;

static const SelectPoint* selectPointAt(int story, unsigned kind, int number) {
    if (!global_selectStories || story < 0 || story >= AGAIN_STORIES || number < 1)
        return nullptr;
    const SelectStory* s = &global_selectStories[story];
    for (int i = 0; i < s->count; ++i)
        if ((unsigned)s->point[i].kind == kind && s->point[i].number == number)
            return &s->point[i];
    return nullptr;
}

static const SelectPoint* selectPointOf(int story, uint64_t task, uint64_t startPoint) {
    if (!global_selectStories || story < 0 || story >= AGAIN_STORIES) return nullptr;
    const SelectStory* s = &global_selectStories[story];
    const SelectPoint* best = nullptr;
    for (int i = 0; i < s->count; ++i) {
        const SelectPoint* one = &s->point[i];
        if (one->task == task && one->startPoint == startPoint
            && (!best || one->kind < best->kind
                || (one->kind == best->kind && one->number < best->number)))
            best = one;
    }
    return best;
}

static uint64_t plainStartPoint(uint64_t startPoint) {
    return startPoint == global_defaultStartPointId ? 0 : startPoint;
}

static uint64_t taskNodeOf(uint64_t ordered, uint64_t task) {
    unsigned listed = 0;
    if (!ordered || !readDword(ordered, &listed)
        || listed > AGAIN_ORDER_NODES_MOST(global_orderedStride))
        return 0;
    for (unsigned i = 0; i < listed; ++i) {
        uint64_t node = 0, id = 0;
        if (!readQword(ordered + AGAIN_ORDER_NODES + 8ull * i, &node)
            || !readQword(node + AGAIN_NODE_ID, &id))
            return 0;
        if (id == task) return node;
    }
    return 0;
}


#define AGAIN_PLACE_LAST 0x7FFFFFFFull

static uint64_t global_giveAllChaptersAt = 0;
static uint64_t global_giveAllEncountersAt = 0;

static int storyIndexOf(int value);
static void classicTick(void);
static void upgradeFixSpawning(void);
static void carryDropped(void);
static void carryLoading(void);
static void upgradeFixArming(void* registers, uint64_t node, unsigned mode, int buying,
                             unsigned newGamePlus);
static void upgradeGateOwing(void* registers, uint64_t continuePoint);

static void keepByteSet(uint64_t at) {
    unsigned char now = 0;
    if (at && readByte(at, &now) && now != 1) writeByte(at, 1);
}

static const char* const listenerUpdateSignature =
    "void __cdecl ScriptManager::ListenerUpdate(void)";

static void gameTick(void*, void*) {
    keepByteSet(global_giveAllChaptersAt);
    keepByteSet(global_giveAllEncountersAt);
    classicTick();
}

static void chaptersAsked(void* registers, void*) {
    const uint64_t rdx = loaderHookRegister(registers, LOADER_REGISTER_RDX);
    if (!(rdx & 0xFFu))
        loaderHookSetRegister(registers, LOADER_REGISTER_RDX, (rdx & ~0xFFull) | 1u);
}

static void savePlaced(void* registers, void*) {
    const unsigned mode = (unsigned)loaderHookRegister(registers, LOADER_REGISTER_R12);
    if (mode == AGAIN_MODE_ENCOUNTERS || mode == AGAIN_MODE_CINEMATICS)
        loaderHookSetRegister(registers, LOADER_REGISTER_RAX, AGAIN_PLACE_LAST);
}

static void areaEntriesAsked(void* registers, void*) {
    const uint64_t rdx = loaderHookRegister(registers, LOADER_REGISTER_RDX);
    if (rdx & 0xFFu)
        loaderHookSetRegister(registers, LOADER_REGISTER_RDX, rdx & ~0xFFull);
}


#define AGAIN_CREATE_NEW_GAME       1u
#define AGAIN_CREATE_CHAPTER_SELECT 3u
#define AGAIN_REQUEST_TYPE          0x00
#define AGAIN_REQUEST_STORY         0x04
#define AGAIN_REQUEST_CHAPTER       0x08
#define AGAIN_REQUEST_TASK          0x10
#define AGAIN_REQUEST_RESTORE_TASK  0x40
#define AGAIN_REQUEST_CHAPTER_TASK  0x48
#define AGAIN_REQUEST_NEW_GAME_PLUS 0x0C
#define AGAIN_NEW_GAME_PLUS_UNSET   0xFFFFFFFFu
#define AGAIN_NO_REGISTER           (-1)

#define AGAIN_NODE_START_POINT 0x90

typedef int      (*CharacterGetter)(uint64_t node, char);
typedef int      (*InventorySetGetter)(uint64_t node, unsigned char);
typedef uint64_t* (*StartRecordIdGetter)(uint64_t node, uint64_t* id);
typedef uint64_t (*LoadoutResolver)(uint64_t loadout);

static CharacterGetter    global_playerCharacter = nullptr;
static InventorySetGetter global_inventorySet = nullptr;
static LoadoutResolver    global_resolveLoadout = nullptr;
static volatile LONG      global_cinematicLoadouts = 0;

struct Conversion {
    int      worked;
    int      choosing;
    int      stepping;
    int      created;
    int      taskGiven;
    int      loaded;
    unsigned mode;
    unsigned story;
    int      entry;
    int      chapter;
    uint64_t chapterTask;
    uint64_t task;
    uint64_t taskNode;
    uint64_t startPoint;
    uint64_t loadout;
    DWORD    creatingThread;
};

static SRWLOCK    global_conversionLock = SRWLOCK_INIT;
static Conversion global_conversion = {};
static volatile LONG global_conversionHooked = 0;

static const unsigned choiceNone = 0;
static const unsigned choiceOff = 1;
static const unsigned choiceClassic = 2;
static const unsigned choiceFullLoadout = 3;

static const LONG rowKindHidden = 0;
static const LONG rowKindSelect = 1;
static const LONG rowKindButton = 2;

static volatile LONG global_rowKind = 0;
static volatile LONG global_startChoice = 0;
static volatile LONG global_startSelect = 0;
static volatile LONG global_offRecordsDue = 0;

static void startChoiceDropped(void) {
    InterlockedExchange(&global_startChoice, (LONG)choiceNone);
    InterlockedExchange(&global_startSelect, 0);
}

static uint64_t global_startPointCopyAt[2] = {};
static uint64_t global_checkpointAt = 0;
static unsigned global_startFlagAt = 0;

static uint64_t global_spawnTask = 0;
static unsigned global_spawnMode = AGAIN_MODE_NONE;
static uint64_t global_spawnLoadout = 0;
static unsigned global_spawnNewGamePlus = AGAIN_NEW_GAME_PLUS_UNSET;
static int      global_createGameInfoRegister = AGAIN_NO_REGISTER;
static unsigned global_createNewGamePlusAt = 0;

struct LoadoutRecord {
    uint64_t loadout;
    uint64_t continuePoint;
    DWORD    thread;
};

static LoadoutRecord global_loadoutRecord = {};

static int      global_populatePlayerRegister = 0;
static unsigned global_populateNodeAt = 0;
static int      global_populateByteRegister = 0;
static int      global_populateContinueRegister = 0;

#define AGAIN_HELD_IN_REGISTER (-1)
static int global_builderContinueRegister = 0;
static int global_builderContinueAt = AGAIN_HELD_IN_REGISTER;

#define AGAIN_QUESTION_ENCOUNTER 0
#define AGAIN_QUESTION_CINEMATIC 1
#define AGAIN_QUESTIONS          2

static const char* const questionName[AGAIN_QUESTIONS] = {
    "is-encounter-select?", "is-cinematic-select?",
};

#define AGAIN_ANSWER_NONE    0
#define AGAIN_ANSWER_FIRST   1
#define AGAIN_ANSWER_STARTED 2

#define AGAIN_ENCOUNTER_START_COPY 1

struct StartAnswer {
    int      phase;
    int      restartPending;
    int      question;
    uint64_t task;
    uint64_t startPoint;
};

static StartAnswer   global_startAnswer = {};
static volatile LONG global_startAnswers = 0;

static int inventorySetOf(uint64_t node) {
    const int set = global_inventorySet(node, 0);
    return set == -1 ? 0 : set;
}

static int workOutConversion(unsigned mode, int row, Conversion* out,
                             char* why, size_t room) {
    const uint64_t source = global_dataSource();
    const int entry = source ? global_rowIndex(source, row) : -1;
    unsigned count = 0;
    uint64_t entries = 0;
    if (entry < 0 || !listOf(global_modeList((int)mode), &count, &entries)
        || (unsigned)entry >= count) {
        formatInto(why, room, "the entry chosen was not found in its list");
        return 0;
    }
    const uint64_t at = entries + (uint64_t)entry * AGAIN_ENTRY_BYTES;
    uint64_t task = 0, startPoint = 0;
    if (!readQword(at + AGAIN_ENTRY_TASK, &task) || !task
        || !readQword(at + AGAIN_ENTRY_START_POINT, &startPoint)) {
        formatInto(why, room, "the entry chosen could not be read");
        return 0;
    }
    unsigned story = 0;
    const int index = readDword(global_storyNowAt, &story) ? storyIndexOf((int)story) : -1;
    if (index < 0) {
        formatInto(why, room, "the story now could not be read");
        return 0;
    }
    const uint64_t plain = plainStartPoint(startPoint);
    const SelectPoint* point = selectPointAt(index, mode, entry + 1);
    if (!point || point->task != task || point->startPoint != plain) {
        formatInto(why, room, "the entry chosen is not the one the mod's list of select start "
                   "points holds there");
        return 0;
    }
    if (!point->chapter) return 0;
    const SelectPoint* chapter = selectPointAt(index, AGAIN_MODE_CHAPTERS, point->chapter);
    if (!chapter) {
        formatInto(why, room, "no chapter's first task comes before the "
                   "entry's task");
        return 0;
    }
    int storyArgument = (int)story;
    const uint64_t taskNode = taskNodeOf(global_orderedList(&storyArgument, 0), task);
    if (!taskNode) {
        formatInto(why, room, "the entry's task was not found in the story's "
                   "ordered list of tasks");
        return 0;
    }
    out->mode = mode;
    out->story = story;
    out->entry = entry;
    out->chapter = point->chapter - 1;
    out->chapterTask = chapter->task;
    out->task = task;
    out->taskNode = taskNode;
    out->startPoint = plain;
    out->loadout = mode == AGAIN_MODE_CINEMATICS && global_cinematicLoadouts ? point->loadout : 0;
    return 1;
}

static unsigned modeNow(void) {
    unsigned mode = AGAIN_MODE_NONE;
    readDword(global_modeAt, &mode);
    return mode;
}

static int selectPage(unsigned mode) {
    return mode == AGAIN_MODE_ENCOUNTERS || mode == AGAIN_MODE_CINEMATICS;
}

static int selectStartsNewGame(unsigned mode) {
    readSelectSettings();
    return mode == AGAIN_MODE_ENCOUNTERS ? global_encounterSelectNewGame != 0
                                         : global_cinematicSelectNewGame != 0;
}

static int conversionUnderWay(unsigned mode, Conversion* copy) {
    AcquireSRWLockShared(&global_conversionLock);
    const Conversion* c = &global_conversion;
    const int under = c->worked && !c->created && c->mode == mode;
    if (copy) *copy = *c;
    ReleaseSRWLockShared(&global_conversionLock);
    return under;
}

static void choiceMade(void* registers, void* user) {
    carryDropped();
    startChoiceDropped();
    AcquireSRWLockExclusive(&global_conversionLock);
    if (global_conversion.choosing || global_conversion.stepping)
        writeDword(global_modeAt, global_conversion.mode);
    memset(&global_conversion, 0, sizeof(global_conversion));
    memset(&global_startAnswer, 0, sizeof(global_startAnswer));
    global_spawnTask = 0;
    global_spawnLoadout = 0;
    global_spawnNewGamePlus = AGAIN_NEW_GAME_PLUS_UNSET;
    ReleaseSRWLockExclusive(&global_conversionLock);
    const unsigned mode = modeNow();
    if (!global_conversionHooked || !selectPage(mode) || !selectStartsNewGame(mode)) return;

    const int row = (int)(uint32_t)loaderHookRegister(registers, (int)(intptr_t)user);
    Conversion worked = {};
    char why[160];
    why[0] = 0;
    int ok = 0;
    AGAIN_TRY { ok = workOutConversion(mode, row, &worked, why, sizeof(why)); }
    AGAIN_EXCEPT {
        ok = 0;
        formatInto(why, sizeof(why), "reading the game's lists faulted");
    }
    if (!ok && !why[0]) return;
    if (!ok || !writeDword(global_modeAt, AGAIN_MODE_CHAPTERS)) {
        if (ok) formatInto(why, sizeof(why), "the area page's mode could not be "
                           "written");
        writeLog("the %s chosen (row %d) runs as the game has it, not going on "
                 "with the story, since %s",
                 mode == AGAIN_MODE_ENCOUNTERS ? "encounter" : "cinematic", row + 1,
                 why);
        return;
    }
    worked.worked = 1;
    worked.choosing = 1;
    AcquireSRWLockExclusive(&global_conversionLock);
    global_conversion = worked;
    ReleaseSRWLockExclusive(&global_conversionLock);
}

static void chapterIndexed(void* registers, void*) {
    const int given = (int)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RAX);
    int read = given;
    AcquireSRWLockExclusive(&global_conversionLock);
    Conversion* c = &global_conversion;
    if (c->choosing) {
        c->choosing = 0;
        writeDword(global_modeAt, c->mode);
        read = c->entry;
        loaderHookSetRegister(registers, LOADER_REGISTER_RAX,
                              (uint64_t)(uint32_t)c->chapter);
    }
    ReleaseSRWLockExclusive(&global_conversionLock);
    if (read != given)
        writeLog("the row chosen gave entry %d to the game where %d was read for "
                 "it; the playthrough goes on from entry %d", given + 1, read + 1,
                 read + 1);
}

static void stepEightReached(void*, void*) {
    AcquireSRWLockExclusive(&global_conversionLock);
    Conversion* c = &global_conversion;
    if (c->worked && !c->created && selectPage(modeNow()) && modeNow() == c->mode
        && writeDword(global_modeAt, AGAIN_MODE_CHAPTERS))
        c->stepping = 1;
    ReleaseSRWLockExclusive(&global_conversionLock);
}

static void stepEightChapterWay(void*, void*) {
    AcquireSRWLockExclusive(&global_conversionLock);
    Conversion* c = &global_conversion;
    if (c->stepping) {
        c->stepping = 0;
        writeDword(global_modeAt, c->mode);
    }
    ReleaseSRWLockExclusive(&global_conversionLock);
}

static unsigned startNewGamePlusOf(uint64_t request, uint64_t gameInfo, unsigned newGamePlusAt) {
    unsigned mode = AGAIN_NEW_GAME_PLUS_UNSET;
    if (!readDword(request + AGAIN_REQUEST_NEW_GAME_PLUS, &mode)
        || (mode == AGAIN_NEW_GAME_PLUS_UNSET
            && (!gameInfo || !readDword(gameInfo + newGamePlusAt, &mode))))
        return AGAIN_NEW_GAME_PLUS_UNSET;
    return mode;
}

static void chapterSelectCreated(void* registers, void* user) {
    const uint64_t request = loaderHookRegister(registers, LOADER_REGISTER_RSI);
    const int nodeRegister = (int)(intptr_t)user;
    AcquireSRWLockExclusive(&global_conversionLock);
    Conversion* c = &global_conversion;
    unsigned type = 0, story = 0, chapter = 0;
    uint64_t taskId = 1, chapterNode = 0, chapterTask = 0, nodeTask = 0;
    int notGiven = 0, chapterNumber = 0;
    unsigned mode = 0;
    if (c->worked && !c->created && (selectPage(modeNow()) || c->loaded)
        && readDword(request + AGAIN_REQUEST_TYPE, &type) && type >= 1
        && type <= AGAIN_CREATE_CHAPTER_SELECT) {
        c->created = 1;
        chapterNode = loaderHookRegister(registers, nodeRegister);
        if (type == AGAIN_CREATE_CHAPTER_SELECT
            && readDword(request + AGAIN_REQUEST_STORY, &story) && story == c->story
            && readDword(request + AGAIN_REQUEST_CHAPTER, &chapter)
            && (int)chapter == c->chapter
            && readQword(request + AGAIN_REQUEST_TASK, &taskId) && !taskId
            && readQword(chapterNode + AGAIN_NODE_ID, &chapterTask)
            && chapterTask == c->chapterTask
            && readQword(c->taskNode + AGAIN_NODE_ID, &nodeTask)
            && nodeTask == c->task
            && writeQword(request + AGAIN_REQUEST_RESTORE_TASK, c->task)) {
            loaderHookSetRegister(registers, nodeRegister, c->taskNode);
            c->taskGiven = 1;
            c->creatingThread = GetCurrentThreadId();
            if (c->mode == AGAIN_MODE_ENCOUNTERS || global_cinematicLoadouts) {
                global_spawnTask = c->task;
                global_spawnMode = c->mode;
                global_spawnLoadout = c->loadout;
                global_spawnNewGamePlus = global_createGameInfoRegister == AGAIN_NO_REGISTER
                    ? AGAIN_NEW_GAME_PLUS_UNSET
                    : startNewGamePlusOf(request,
                                         loaderHookRegister(registers,
                                                            global_createGameInfoRegister),
                                         global_createNewGamePlusAt);
            }
        } else if (!c->loaded || type == AGAIN_CREATE_CHAPTER_SELECT) {
            notGiven = 1;
            chapterNumber = c->chapter + 1;
            mode = c->mode;
        }
    }
    ReleaseSRWLockExclusive(&global_conversionLock);
    if (notGiven)
        writeLog("the save of the %s chosen was made as the game's own (create "
                 "type %u) from the start of chapter %d, since the creation was "
                 "not as worked out at the choice",
                 mode == AGAIN_MODE_ENCOUNTERS ? "encounter" : "cinematic", type,
                 chapterNumber);
}

#define AGAIN_NATIVE_FUNCTION 0x08
#define AGAIN_PLAIN_CALL_AT   0x79
#define AGAIN_PLAIN_STORE_AT  0x13
static const char* const plainCallCode =
    "48 8B 46 08 4D 8B CF 4C 8B C7 8B D5 48 8D 4C 24 28 FF D0";
static const char* const plainStoreCode = "4C 8B 00 4D 89 06";

typedef uint64_t* (*PlainNativeFunction)(uint64_t* answer, int count,
                                         const uint64_t* arguments,
                                         uint64_t native);

static int swapNative(uint64_t native, uint64_t table, uint64_t mine, volatile LONG64* code) {
    uint64_t own = 0, caller = 0, held = 0;
    if (!readQword(native, &own) || (table ? own != table : !inData(own))
        || !readQword(own, &caller)
        || !codeMatches(caller + AGAIN_PLAIN_CALL_AT, plainCallCode)
        || !codeMatches(caller + AGAIN_PLAIN_CALL_AT + AGAIN_PLAIN_STORE_AT, plainStoreCode)
        || !readQword(native + AGAIN_NATIVE_FUNCTION, &held))
        return 0;
    const uint64_t known = (uint64_t)*code;
    if (held == mine) return known != 0;
    if (known ? held != known : !inCode(held)) return 0;
    if (!known) InterlockedExchange64(code, (LONG64)held);
    uint64_t before = 0;
    AGAIN_TRY {
        before = (uint64_t)InterlockedCompareExchange64(
            (volatile LONG64*)(uintptr_t)(native + AGAIN_NATIVE_FUNCTION),
            (LONG64)mine, (LONG64)held);
    }
    AGAIN_EXCEPT { before = 0; }
    if (before == held || before == mine) return 1;
    if (!known) InterlockedExchange64(code, 0);
    return 0;
}

static uint64_t      global_questionNative[AGAIN_QUESTIONS];
static volatile LONG64 global_questionCode[AGAIN_QUESTIONS];
static uint64_t      global_questionTable = 0;
static volatile LONG global_questionReplaced[AGAIN_QUESTIONS];

static volatile LONG   global_answeringThread = 0;
static volatile LONG   global_answeringQuestion = -1;
static volatile LONG64 global_answeringNode = 0;

static uint64_t* askQuestion(int question, uint64_t* answer, int count,
                             const uint64_t* arguments, uint64_t native) {
    uint64_t* given = ((PlainNativeFunction)(uintptr_t)global_questionCode[question])(
        answer, count, arguments, native);
    if (given && global_answeringThread == (LONG)GetCurrentThreadId()
        && global_answeringQuestion == question)
        writeQword((uint64_t)(uintptr_t)given, 1);
    return given;
}

static uint64_t* askEncounterSelect(uint64_t* answer, int count,
                                    const uint64_t* arguments, uint64_t native) {
    return askQuestion(AGAIN_QUESTION_ENCOUNTER, answer, count, arguments, native);
}

static uint64_t* askCinematicSelect(uint64_t* answer, int count,
                                    const uint64_t* arguments, uint64_t native) {
    return askQuestion(AGAIN_QUESTION_CINEMATIC, answer, count, arguments, native);
}

static const PlainNativeFunction questionAnswerer[AGAIN_QUESTIONS] = {
    askEncounterSelect, askCinematicSelect,
};

static int replaceQuestion(int question) {
    if (global_questionReplaced[question]) return 1;
    if (!global_questionCode[question]
        || !swapNative(global_questionNative[question], global_questionTable,
                       (uint64_t)(uintptr_t)questionAnswerer[question],
                       &global_questionCode[question]))
        return 0;
    InterlockedExchange(&global_questionReplaced[question], 1);
    return 1;
}

static void restorePointStored(void*, void*) {
    AcquireSRWLockExclusive(&global_conversionLock);
    Conversion* c = &global_conversion;
    uint64_t checkpoint = 0;
    int unwritten = 0;
    StartAnswer armed = {};
    if (c->taskGiven && c->creatingThread == GetCurrentThreadId()) {
        c->creatingThread = 0;
        unwritten = c->startPoint
            && (!readQword(global_checkpointAt, &checkpoint) || !checkpoint
                || !writeQword(checkpoint + global_startPointCopyAt[0], c->startPoint)
                || !writeQword(checkpoint + global_startPointCopyAt[1], c->startPoint));
        if (c->startPoint && !unwritten && global_startAnswers) {
            armed.phase = AGAIN_ANSWER_FIRST;
            armed.question = c->mode == AGAIN_MODE_ENCOUNTERS
                           ? AGAIN_QUESTION_ENCOUNTER : AGAIN_QUESTION_CINEMATIC;
            armed.task = c->task;
            armed.startPoint = c->startPoint;
        }
    }
    ReleaseSRWLockExclusive(&global_conversionLock);
    if (unwritten)
        writeLog("the new save restores at its task's default start point, since "
                 "the entry's own could not be written");
    if (armed.phase == AGAIN_ANSWER_NONE) return;
    if (!replaceQuestion(armed.question)) {
        writeLog("the %s chosen may start without the levels its task's start "
                 "script loads for the game's own select, since the game's %s is "
                 "not a script native as expected",
                 armed.question == AGAIN_QUESTION_ENCOUNTER ? "encounter" : "cinematic",
                 questionName[armed.question]);
        return;
    }
    AcquireSRWLockExclusive(&global_conversionLock);
    global_startAnswer = armed;
    ReleaseSRWLockExclusive(&global_conversionLock);
}

static void startScriptCalling(void* registers, void*) {
    const uint64_t node = loaderHookRegister(registers, LOADER_REGISTER_RSI);
    uint64_t task = 0, startPoint = 0;
    const int read = readQword(node + AGAIN_NODE_ID, &task)
                  && readQword(node + AGAIN_NODE_START_POINT, &startPoint);
    int question = -1;
    AcquireSRWLockExclusive(&global_conversionLock);
    StartAnswer* a = &global_startAnswer;
    if (a->phase != AGAIN_ANSWER_NONE) {
        const int restarted = a->restartPending;
        a->restartPending = 0;
        if (read && task == a->task && startPoint == a->startPoint
            && (a->phase == AGAIN_ANSWER_FIRST || restarted)) {
            a->phase = AGAIN_ANSWER_STARTED;
            question = a->question;
        }
    }
    ReleaseSRWLockExclusive(&global_conversionLock);
    if (question < 0) return;
    InterlockedExchange64(&global_answeringNode, (LONG64)node);
    InterlockedExchange(&global_answeringQuestion, question);
    InterlockedExchange(&global_answeringThread, (LONG)GetCurrentThreadId());
}

static void startScriptCalled(void* registers, void*) {
    if (global_answeringThread != (LONG)GetCurrentThreadId()
        || (uint64_t)global_answeringNode
               != loaderHookRegister(registers, LOADER_REGISTER_RSI))
        return;
    InterlockedExchange(&global_answeringThread, 0);
    InterlockedExchange(&global_answeringQuestion, -1);
    InterlockedExchange64(&global_answeringNode, 0);
}

static void checkpointRestarting(void*, void*) {
    AcquireSRWLockExclusive(&global_conversionLock);
    if (global_startAnswer.phase == AGAIN_ANSWER_STARTED)
        global_startAnswer.restartPending = 1;
    ReleaseSRWLockExclusive(&global_conversionLock);
}

static void checkpointCommitting(void* registers, void*) {
    if ((uint32_t)loaderHookRegister(registers, LOADER_REGISTER_R8)
        != AGAIN_ENCOUNTER_START_COPY)
        return;
    AcquireSRWLockExclusive(&global_conversionLock);
    if (global_startAnswer.phase == AGAIN_ANSWER_STARTED
        && !global_startAnswer.restartPending)
        memset(&global_startAnswer, 0, sizeof(global_startAnswer));
    ReleaseSRWLockExclusive(&global_conversionLock);
}

static void flowSaveStarting(void) {
    AcquireSRWLockExclusive(&global_conversionLock);
    Conversion* c = &global_conversion;
    if (c->created) {
        if (selectPage(modeNow())) writeDword(global_modeAt, AGAIN_MODE_NONE);
        memset(c, 0, sizeof(*c));
    }
    ReleaseSRWLockExclusive(&global_conversionLock);
}

static void loadingLeft(void* registers, void*) {
    uint64_t root = 0;
    unsigned char starts = 0;
    if (readQword(loaderHookRegister(registers, LOADER_REGISTER_RCX) + 8, &root)
        && readByte(root + global_startFlagAt, &starts) && starts)
        flowSaveStarting();
}

static void saveEndStarting(void* registers, void*) {
    if (loaderHookRegister(registers, LOADER_REGISTER_RDX) & 0xFFu)
        flowSaveStarting();
}

static void loadoutChosen(void* registers, void*) {
    upgradeFixSpawning();
    AcquireSRWLockExclusive(&global_conversionLock);
    const uint64_t task = global_spawnTask;
    const unsigned mode = global_spawnMode;
    const uint64_t loadout = global_spawnLoadout;
    const unsigned newGamePlus = global_spawnNewGamePlus;
    const int recordLeft = global_loadoutRecord.loadout != 0;
    global_spawnTask = 0;
    global_spawnLoadout = 0;
    global_spawnNewGamePlus = AGAIN_NEW_GAME_PLUS_UNSET;
    memset(&global_loadoutRecord, 0, sizeof(global_loadoutRecord));
    ReleaseSRWLockExclusive(&global_conversionLock);
    if (recordLeft)
        writeLog("the cinematic chosen started with the weapons and items cinematic "
                 "select gives, not those of the encounter before it, since the game "
                 "did not build its inventory where expected");
    if (!task) return;
    const uint64_t player = loaderHookRegister(registers, global_populatePlayerRegister);
    uint64_t node = 0, nodeTask = 0;
    const char* why = nullptr;
    if (!readQword(player + global_populateNodeAt, &node)
        || !readQword(node + AGAIN_NODE_ID, &nodeTask))
        why = "the task of the player's first start could not be read";
    else if (nodeTask != task)
        why = "the player's first start after its save was for another task";
    else {
        const uint64_t held = loaderHookRegister(registers, global_populateByteRegister);
        if (!(held & 0xFFu)
            && !loaderHookSetRegister(registers, global_populateByteRegister,
                                      (held & ~0xFFull) | 1u))
            why = "the loader could not change the game's choice of a loadout";
        else {
            uint64_t resolved = 0;
            if (loadout) {
                AGAIN_TRY { resolved = global_resolveLoadout(loadout); }
                AGAIN_EXCEPT { resolved = 0; }
                if (resolved) {
                    AcquireSRWLockExclusive(&global_conversionLock);
                    global_loadoutRecord.loadout = loadout;
                    global_loadoutRecord.continuePoint =
                        loaderHookRegister(registers, global_populateContinueRegister);
                    global_loadoutRecord.thread = GetCurrentThreadId();
                    ReleaseSRWLockExclusive(&global_conversionLock);
                } else
                    writeLog("the cinematic chosen starts with the weapons and items cinematic "
                             "select gives, not those of the encounter before it, since the game "
                             "does not have that loadout at the cinematic's start");
            }
            upgradeFixArming(registers, node, mode,
                             mode == AGAIN_MODE_ENCOUNTERS || resolved != 0, newGamePlus);
        }
    }
    if (why)
        writeLog(mode == AGAIN_MODE_ENCOUNTERS
                 ? "the encounter chosen starts with its chapter's weapons and items, "
                   "not the encounter's, since %s"
                 : "the cinematic chosen starts with its chapter's weapons and items, "
                   "since %s", why);
}

static void inventorySetBuilding(void* registers, void*) {
    uint64_t continuePoint = loaderHookRegister(registers, global_builderContinueRegister);
    if (global_builderContinueAt != AGAIN_HELD_IN_REGISTER
        && !readQword(continuePoint + (uint64_t)global_builderContinueAt, &continuePoint))
        return;
    upgradeGateOwing(registers, continuePoint);
    uint64_t loadout = 0;
    AcquireSRWLockExclusive(&global_conversionLock);
    LoadoutRecord* r = &global_loadoutRecord;
    if (r->loadout && r->continuePoint == continuePoint
        && r->thread == GetCurrentThreadId()) {
        loadout = r->loadout;
        memset(r, 0, sizeof(*r));
    }
    ReleaseSRWLockExclusive(&global_conversionLock);
    if (!loadout) return;
    uint64_t resolved = 0;
    AGAIN_TRY { resolved = global_resolveLoadout(loadout); }
    AGAIN_EXCEPT { resolved = 0; }
    const char* why = nullptr;
    if (!resolved)
        why = "the game does not have that loadout at the cinematic's start";
    else if (!loaderHookSetRegister(registers, LOADER_REGISTER_RBX, loadout))
        why = "the loader could not change the loadout the game builds from";
    if (why)
        writeLog("the cinematic chosen starts with the weapons and items cinematic "
                 "select gives, not those of the encounter before it, since %s", why);
}


#define AGAIN_NUMBERED       20
#define AGAIN_AUTOSAVE_ENTRY 20
#define AGAIN_PROFILE_ENTRY  21
#define AGAIN_TABLE_ENTRIES  22
#define AGAIN_EXTRAS         30
#define AGAIN_FIRST_EXTRA    21
#define AGAIN_VIRTUAL_SLOT   0x100
#define AGAIN_SECOND_NUMBERED_SUFFIX 50
#define AGAIN_EXTRA_SUFFIX           100
#define AGAIN_SUFFIX_BYTES   4
#define AGAIN_NAME_BYTES     16
#define AGAIN_NOT_HANDLED    (-1)
#define AGAIN_NO_SLOT        (-1)

#define AGAIN_NAME_NONE      0
#define AGAIN_NAME_NUMBERED  1
#define AGAIN_NAME_AUTOSAVE  2
#define AGAIN_NAME_PROFILE   3
#define AGAIN_NAME_EXTRA     4

static const char saveFolderPrefix[] = "SAVEFILE";

static char     global_extraSuffix[AGAIN_STORIES][AGAIN_EXTRAS][AGAIN_SUFFIX_BYTES];
static char     global_gameSuffix[AGAIN_STORIES][AGAIN_TABLE_ENTRIES][AGAIN_SUFFIX_BYTES];
static uint64_t global_gamePointer[AGAIN_STORIES][AGAIN_TABLE_ENTRIES];
static uint64_t global_suffixTable[AGAIN_STORIES];
static uint64_t global_debugFoldersAt = 0;
static uint64_t global_leftBehindValueAt = 0;

#define AGAIN_SAVERS           3
#define AGAIN_SAVER_SYNC       0
#define AGAIN_SAVER_GAME       2
#define AGAIN_SAVER_BUSY_FIRST 1
#define AGAIN_SAVER_BUSY_LAST  6

#define AGAIN_JOB_SAVE 1
#define AGAIN_JOB_LOAD 2
#define AGAIN_JOB_SYNC 3

#define AGAIN_WORKER_JOB        0x00
#define AGAIN_WORKER_STORY      0x08
#define AGAIN_WORKER_STATE      0x0C
#define AGAIN_WORKER_SLOT       0x14
#define AGAIN_WORKER_NAME       0x18
#define AGAIN_WORKER_NAME_BYTES 0x20
#define AGAIN_WORKER_RUNNING    1
#define AGAIN_WORKER_FINISHED   2

#define AGAIN_LIST_NAME_BYTES   0x20
#define AGAIN_LIST_RECORD_BYTES 0x530
#define AGAIN_LIST_TIME_BYTES   0x30
#define AGAIN_LIST_STORY_BYTES  22

#define AGAIN_OBJECT_ROWS       0xB0
#define AGAIN_ROW_BYTES         0x608
#define AGAIN_ROW_HAS_SAVE      0x20
#define AGAIN_ROW_SEPARATOR     0x580

struct SaveLayout {
    uint32_t manager;
    uint32_t managerWorker;
    uint32_t managerReloadMask;
    uint32_t managerAutosaveSlot;
    uint32_t managerLoadedSlot;
    uint32_t managerSavers;
    uint32_t saverBytes;
    uint32_t saverStatus;
    uint32_t saverJobMode;
    uint32_t saverJobSlot;
    uint32_t saverJobStory;
    uint32_t saverRequestMode;
    uint32_t saverRequestStory;
    uint32_t saverRequestSlot;
    uint32_t saverPending;
    uint32_t workerList;
    uint32_t workerDirectoryByte;
    uint32_t directoryBytes;
    uint32_t listNames;
    uint32_t listRecords;
    uint32_t listTimes;
    uint32_t listMarks;
    uint32_t listCount;
    uint32_t listSelectableNames;
    uint32_t listSelectableRecords;
    uint32_t listSelectableTimes;
    uint32_t listSelectableCount;
    uint32_t listExists;
    uint32_t listFailed;
    uint32_t listMost;
    uint32_t objectBytes;
    uint32_t objectCount;
    uint32_t objectPrefix;
    uint32_t objectMode;
    uint32_t rootKind;
    uint32_t rootName[2];
    uint32_t rootPage;
};

static const SaveLayout partOneSaveLayout = {
    0x04730880, 0x5D8, 0x600, 0x608, 0x610,
    0x20, 0x1E0,
    0x40, 0x50, 0x54, 0x58,
    0x1A4, 0x1A8, 0x1AC, 0x1CA,
    0xF8, 0, 0,
    0x00000, 0x00AC0, 0x1C8E0, 0x1D900, 0x1D958,
    0x1D960, 0x1E420, 0x3A240, 0x3B2B8,
    0x3B2C0, 0x3B2EC, 86,
    0x8568, 0x8560, 0, 0x8564,
    0xA98, { 0x3C728, 0x3C748 }, 0xAA8,
};

static const SaveLayout partTwoSaveLayout = {
    0x0934BFA0, 0x5A8, 0x5D8, 0x5E0, 0x5E8,
    0x20, 0x1D0,
    0x38, 0x48, 0x4C, 0x50,
    0x19C, 0x1A0, 0x1A4, 0x1C5,
    0x110, 0x38, 0x581A0,
    0x00008, 0x01008, 0x2A808, 0x2C008, 0x2C088,
    0x2C090, 0x2D090, 0x56890, 0x58110,
    0x58118, 0x5815A, 128,
    0x8570, 0x8560, 0x8564, 0x8568,
    0xA1C, { 0xB0D6C, 0xB0D8C }, 0,
};

static const SaveLayout* global_saveLayout = nullptr;
static uint64_t global_saveManager = 0;

static uint64_t global_saveStoryNowAt = 0;
static uint64_t global_rowFiller = 0;
static uint64_t global_syncRequest = 0;
static uint64_t global_rootGameGetter = 0;
static uint32_t global_syncTestSlot[2] = {};
static uint64_t global_dialogStatusAt = 0;
static uint64_t global_recordHolderAt = 0;
static uint64_t global_recordVirtual = 0;
static uint64_t global_recordReadAt[2] = {};

typedef uint64_t (*RootGameGetter)(void);

#define AGAIN_GAME_STACK (8u * LOADER_REGISTER_COUNT)

static uint64_t gameStackOf(void* registers) {
    return (uint64_t)(uintptr_t)registers + AGAIN_GAME_STACK;
}

static uint64_t stackWordAt(void* registers, unsigned offset) {
    uint64_t word = 0;
    readQword(gameStackOf(registers) + offset, &word);
    return word;
}

static uint64_t currentKey(void) {
    if (IsThreadAFiber()) return (uint64_t)(uintptr_t)GetCurrentFiber();
    return (uint64_t)GetCurrentThreadId() | (1ull << 63);
}

static int readName(uint64_t at, char* name) {
    name[0] = 0;
    if (at < AGAIN_SMALLEST_POINTER || at > AGAIN_LARGEST_POINTER) return 0;
    int ok = 0;
    AGAIN_TRY {
        const char* text = (const char*)(uintptr_t)at;
        for (int i = 0; i < AGAIN_NAME_BYTES && !ok; ++i) {
            name[i] = text[i];
            ok = !text[i];
        }
    }
    AGAIN_EXCEPT { ok = 0; }
    if (!ok) name[0] = 0;
    return ok;
}

static int storyIndexOf(int value) {
    if (global_game == AGAIN_GAME_PART_TWO)
        return value == 0 || value == 1 ? value : AGAIN_NOT_HANDLED;
    unsigned leftBehind = 0;
    if (!readDword(global_leftBehindValueAt, &leftBehind)) return AGAIN_NOT_HANDLED;
    return (unsigned)value == leftBehind ? 1 : 0;
}

static const char* storyNameOf(int story) {
    if (story == 0) return "the main story";
    return global_game == AGAIN_GAME_PART_ONE ? "Left Behind" : "the chronological story";
}

static int classifyName(const char* name, int story, int* number) {
    *number = -1;
    const size_t prefix = sizeof(saveFolderPrefix) - 1;
    if (strncmp(name, saveFolderPrefix, prefix) != 0) return AGAIN_NAME_NONE;
    const char* suffix = name + prefix;
    for (int j = 0; j < AGAIN_TABLE_ENTRIES; ++j) {
        if (strcmp(suffix, global_gameSuffix[story][j]) != 0) continue;
        *number = j;
        return j < AGAIN_NUMBERED         ? AGAIN_NAME_NUMBERED
             : j == AGAIN_AUTOSAVE_ENTRY ? AGAIN_NAME_AUTOSAVE : AGAIN_NAME_PROFILE;
    }
    for (int i = 0; i < AGAIN_EXTRAS; ++i)
        if (strcmp(suffix, global_extraSuffix[story][i]) == 0) {
            *number = AGAIN_FIRST_EXTRA + i;
            return AGAIN_NAME_EXTRA;
        }
    return AGAIN_NAME_NONE;
}

static int fixedAnswerOf(int kind, int number) {
    if (kind == AGAIN_NAME_NUMBERED) return number;
    if (kind == AGAIN_NAME_AUTOSAVE) return AGAIN_AUTOSAVE_ENTRY;
    if (kind == AGAIN_NAME_PROFILE) return AGAIN_PROFILE_ENTRY;
    return AGAIN_NO_SLOT;
}

static int virtualSlotOf(int save) {
    return AGAIN_VIRTUAL_SLOT + save - AGAIN_FIRST_EXTRA;
}

static uint64_t tableEntryAt(int story, int slot) {
    return global_suffixTable[story] + 8ull * (unsigned)slot;
}

static uint64_t modPointerOf(int story, int save) {
    return (uint64_t)(uintptr_t)global_extraSuffix[story][save - AGAIN_FIRST_EXTRA];
}


#define AGAIN_LENDS_MOST         8
#define AGAIN_CONTEXTS_MOST      4
#define AGAIN_REFUSALS_MOST      2
#define AGAIN_REFUSAL_MARKS_MOST 4
#define AGAIN_STARTS_MOST        8
#define AGAIN_COPY_TRIES         4096
#define AGAIN_CONTEXT_WINDOW     0x2000

#define AGAIN_PURPOSE_SAVE        1
#define AGAIN_PURPOSE_NEW_SAVE    2
#define AGAIN_PURPOSE_LOAD        3
#define AGAIN_PURPOSE_LENS        4
#define AGAIN_PURPOSE_RESERVATION 5
#define AGAIN_PURPOSE_RECOVERY    6

struct LendClaim {
    int       open;
    uint64_t  key;
    ULONGLONG time;
    int       fromTick;
};

struct CountAdjustment {
    uint64_t      at;
    unsigned char held;
};

struct LendRecord {
    int             present;
    int             story;
    int             slot;
    int             save;
    int             purpose;
    ULONGLONG       madeTime;
    LendClaim       claim;
    int             saveSeen;
    int             loadSeen;
    int             saveInUse;
    int             syncOwed;
    int             syncSeen;
    ULONGLONG       modSyncTime;
    CountAdjustment count;
};

#define AGAIN_CONTEXT_DECISION 1
#define AGAIN_CONTEXT_NEW_SAVE 2

struct LendContext {
    int       present;
    int       kind;
    int       fromTick;
    uint64_t  key;
    uint64_t  stackTop;
    int       story;
    int       slot;
    int       save;
    ULONGLONG madeTime;
};

struct LiveRefusal {
    int       present;
    uint64_t  key;
    char      name[AGAIN_NAME_BYTES];
    ULONGLONG madeTime;
};

struct RefusalMark {
    int       present;
    int       story;
    int       save;
    ULONGLONG madeTime;
};

struct StartInFlight {
    int       present;
    uint64_t  key;
    uint64_t  entryRsp;
    int       mode;
    int       story;
    int       slot;
    ULONGLONG time;
};

struct LendState {
    LendRecord  lend[AGAIN_LENDS_MOST];
    LendContext context[AGAIN_CONTEXTS_MOST];
    LiveRefusal refusal[AGAIN_REFUSALS_MOST];
};

static SRWLOCK       global_lendLock = SRWLOCK_INIT;
static SRWLOCK       global_tickLock = SRWLOCK_INIT;
static SRWLOCK       global_rowsLock = SRWLOCK_INIT;
static volatile LONG global_lendVersion = 0;
static LendState     global_lendState;
static RefusalMark   global_refusalMark[AGAIN_REFUSAL_MARKS_MOST];
static StartInFlight global_startInFlight[AGAIN_STARTS_MOST];

static inline void beginLendChange(void) { InterlockedIncrement(&global_lendVersion); }
static inline void endLendChange(void)   { InterlockedIncrement(&global_lendVersion); }

static int copyLendState(LendState* out) {
    for (int attempt = 0; attempt < AGAIN_COPY_TRIES; ++attempt) {
        const LONG before = global_lendVersion;
        if (!(before & 1)) {
            MemoryBarrier();
            memcpy(out, (const void*)&global_lendState, sizeof(*out));
            MemoryBarrier();
            if (global_lendVersion == before) return 1;
        }
        if ((attempt & 63) != 63) YieldProcessor();
        else SwitchToThread();
    }
    return 0;
}

static void lendsOfTables(LendState* out) {
    memset(out, 0, sizeof(*out));
    int used = 0;
    for (int s = 0; s < AGAIN_STORIES; ++s)
        for (int k = 0; k < AGAIN_NUMBERED && used < AGAIN_LENDS_MOST; ++k) {
            uint64_t held = 0;
            if (!readQword(tableEntryAt(s, k), &held) || held == global_gamePointer[s][k])
                continue;
            for (int i = 0; i < AGAIN_EXTRAS; ++i) {
                if (held != modPointerOf(s, AGAIN_FIRST_EXTRA + i)) continue;
                LendRecord* lend = &out->lend[used++];
                lend->present = 1;
                lend->story = s;
                lend->slot = k;
                lend->save = AGAIN_FIRST_EXTRA + i;
                break;
            }
        }
}

static int lendLive(const LendRecord* lend) {
    uint64_t held = 0;
    return lend->present && readQword(tableEntryAt(lend->story, lend->slot), &held)
        && held == modPointerOf(lend->story, lend->save);
}

static const LendContext* contextFor(const LendState* state, int kind, uint64_t key,
                                     uint64_t rsp, int story) {
    for (int c = 0; c < AGAIN_CONTEXTS_MOST; ++c) {
        const LendContext* one = &state->context[c];
        if (!one->present || one->kind != kind || one->key != key || one->story != story
            || rsp >= one->stackTop || rsp + AGAIN_CONTEXT_WINDOW < one->stackTop)
            continue;
        for (int l = 0; l < AGAIN_LENDS_MOST; ++l) {
            const LendRecord* lend = &state->lend[l];
            if (lend->story == one->story && lend->slot == one->slot
                && lend->save == one->save && lendLive(lend))
                return one;
        }
    }
    return nullptr;
}


#define AGAIN_ROW_VIEWS     64
#define AGAIN_COUNT_VIEW    AGAIN_ROW_VIEWS
#define AGAIN_EMPTY_VIEW    (AGAIN_ROW_VIEWS + 1)
#define AGAIN_VIEWS_PER_SET (AGAIN_ROW_VIEWS + 2)
#define AGAIN_VIEW_SETS     2
#define AGAIN_ROWS_MOST     52
#define AGAIN_GAME_ROWS     22

#define AGAIN_ROW_KIND_NONE      0
#define AGAIN_ROW_KIND_AUTOSAVE  1
#define AGAIN_ROW_KIND_NEW_SAVE  2
#define AGAIN_ROW_KIND_SEPARATOR 3
#define AGAIN_ROW_KIND_NUMBERED  4
#define AGAIN_ROW_KIND_EXTRA     5

struct RowDescriptor {
    int  kind;
    int  number;
    char name[AGAIN_NAME_BYTES];
};

struct RowSet {
    int           count;
    RowDescriptor row[AGAIN_ROW_VIEWS];
};

#define AGAIN_PAGE_MODE_LOAD     0u
#define AGAIN_PAGE_MODE_FULL     1u
#define AGAIN_PAGE_MODE_NEW_SAVE 2u

static uint8_t*      global_rowViews = nullptr;
static volatile LONG global_rowViewSetShown = 0;
static RowSet        global_rowSet[AGAIN_VIEW_SETS];

static uint64_t      global_rowsObject = 0;
static uint64_t      global_rowsList = 0;
static int           global_rowsStory = 0;
static char          global_rowsLeaveOut[AGAIN_NAME_BYTES];
static volatile LONG global_rowsHandled = 0;
static volatile LONG global_rowsOwed = 0;
static volatile LONG global_rowsActive = 0;
static volatile LONG global_rowsFaulted = 0;
static volatile LONG global_rowsOff = 0;
static volatile LONG global_rowsChecked = 0;
static volatile LONG global_rowsCompletedOnly = 0;
static volatile LONG global_rowsAnySave = 0;
static uint64_t      global_rowCountEntry = 0;
static uint64_t      global_rowFileEntry = 0;
static uint64_t      global_rowDataEntry = 0;


#define AGAIN_RULE_FIXED      0
#define AGAIN_RULE_SEARCH     1
#define AGAIN_RULE_FILTER     2
#define AGAIN_RULE_PRESS      3
#define AGAIN_RULE_ROW        4
#define AGAIN_RULE_CHOOSER    5
#define AGAIN_RULE_LIVE       6
#define AGAIN_RULE_NEWSAVE    7
#define AGAIN_RULE_DECISION_A 8
#define AGAIN_RULE_DECISION_B 9

struct LookupCaller {
    uint32_t back;
    int      rule;
};

static const LookupCaller* global_lookupCallers = nullptr;
static int                 global_lookupCallerCount = 0;
static uint64_t            global_lookup = 0;
static unsigned            global_lookupReturnAt = 0;
static int                 global_lookupNameRegister = 0;

static volatile LONG   global_savesPlaced = 0;
static volatile LONG   global_backupsPlaced = 0;
static volatile LONG   global_selfTested = 0;
static volatile LONG   global_savesOn = 0;
static volatile LONG   global_backupsOn = 0;
static volatile LONG   global_savesEnded = 0;
static volatile LONG64 global_selfTestKey = 0; 
static volatile LONG   global_workerThread = 0;
static volatile LONG   global_lookupFaulted = 0;
static volatile LONG   global_tickFaulted = 0;
static volatile LONG   global_filterLined[AGAIN_STORIES][AGAIN_EXTRAS];

#define AGAIN_SAVEDATA_TEXT_BYTES 1024
#define AGAIN_PATH_CHARACTERS     1100

static wchar_t       global_savedataPath[AGAIN_PATH_CHARACTERS];
static wchar_t       global_gamedataPath[AGAIN_PATH_CHARACTERS];
static volatile LONG global_pathsKnown = 0;
static uint64_t      global_savedataTextAt = 0;
static uint64_t      global_gamedataRootTextAt = 0;
static uint64_t      global_gamedataUserAt = 0;

static int savePathOf(const wchar_t* root, const char* folder, const wchar_t* file,
                      wchar_t* out) {
    wchar_t plain[AGAIN_PATH_CHARACTERS];
    if (_snwprintf_s(plain, AGAIN_PATH_CHARACTERS, _TRUNCATE, L"%s\\%S%s%s", root,
                     folder, file ? L"\\" : L"", file ? file : L"") < 0)
        return 0;
    const size_t n = wcslen(plain);
    const int onDrive = n >= 3 && plain[1] == L':' && plain[2] == L'\\';
    out[0] = 0;
    if (onDrive && n >= MAX_PATH - 1
        && wcscpy_s(out, AGAIN_PATH_CHARACTERS, L"\\\\?\\") != 0)
        return 0;
    return wcscat_s(out, AGAIN_PATH_CHARACTERS, plain) == 0;
}

static void windowsErrorText(DWORD code, char* out, size_t room) {
    out[0] = 0;
    const DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM
                                   | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                                   out, (DWORD)room, nullptr);
    size_t used = n < room ? n : 0;
    while (used && (out[used - 1] == '\n' || out[used - 1] == '\r'
                    || out[used - 1] == ' ' || out[used - 1] == '.'))
        --used;
    out[used] = 0;
    if (!used) formatInto(out, room, "Windows error %lu", (unsigned long)code);
}

static int extraListable(const char* name, int story, int save) {
    if ((LONG)GetCurrentThreadId() != global_workerThread) {
        uint64_t worker = 0;
        unsigned state = 0;
        char writing[AGAIN_WORKER_NAME_BYTES];
        if (readQword(global_saveManager + global_saveLayout->managerWorker, &worker)
            && worker && readDword(worker + AGAIN_WORKER_STATE, &state)
            && state == AGAIN_WORKER_RUNNING
            && readMemory(worker + AGAIN_WORKER_NAME, writing, sizeof(writing))) {
            writing[sizeof(writing) - 1] = 0;
            if (strcmp(writing, name) == 0) return 0;
        }
    }
    wchar_t path[AGAIN_PATH_CHARACTERS];
    if (!global_pathsKnown
        || !savePathOf(global_savedataPath, name, L"params.json", path))
        return 0;
    const HANDLE file = CreateFileW(path, GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (!InterlockedExchange(&global_filterLined[story][save - AGAIN_FIRST_EXTRA], 1)) {
            char text[256];
            windowsErrorText(error, text, sizeof(text));
            writeLog("Save Game %d of %s is left out of the save list until its "
                     "params.json can be opened (%s)", save, storyNameOf(story), text);
        }
        return 0;
    }
    CloseHandle(file);
    return 1;
}

static int ruleOfCaller(uint64_t back) {
    const uint64_t at = back - global_moduleBase;
    for (int i = 0; i < global_lookupCallerCount; ++i)
        if (global_lookupCallers[i].back == at) return global_lookupCallers[i].rule;
    return AGAIN_RULE_FIXED;
}

static void lendStateFor(LendState* state) {
    if (!copyLendState(state)) lendsOfTables(state);
}

static int decisionAnswerOf(int rule, int kind, int number, int story, uint64_t key,
                            uint64_t rsp) {
    LendState state;
    lendStateFor(&state);
    int answer = fixedAnswerOf(kind, number);
    for (int l = 0; l < AGAIN_LENDS_MOST; ++l) {
        const LendRecord* lend = &state.lend[l];
        if (lend->story != story || !lendLive(lend)) continue;
        const int isTarget = kind == AGAIN_NAME_EXTRA && number == lend->save;
        if (rule == AGAIN_RULE_DECISION_A) {
            if (isTarget || (kind == AGAIN_NAME_NUMBERED && number == lend->slot))
                answer = AGAIN_NO_SLOT;
        } else if (isTarget) {
            answer = lend->slot;
        }
    }
    const LendContext* context = contextFor(&state, AGAIN_CONTEXT_DECISION, key, rsp, story);
    if (context) {
        if (kind == AGAIN_NAME_NUMBERED && number == context->slot) answer = AGAIN_NO_SLOT;
        if (kind == AGAIN_NAME_EXTRA && number == context->save) answer = context->slot;
    }
    return answer;
}

static int lookupAnswerOf(int rule, const char* name, int kind, int number, int story,
                          int game, void* registers) {
    const int fixed = fixedAnswerOf(kind, number);
    const int extra = kind == AGAIN_NAME_EXTRA;
    switch (rule) {
    case AGAIN_RULE_FILTER:
        return extra && extraListable(name, story, number) ? virtualSlotOf(number) : fixed;
    case AGAIN_RULE_PRESS:
    case AGAIN_RULE_ROW:
    case AGAIN_RULE_CHOOSER:
        return extra ? virtualSlotOf(number) : fixed;
    case AGAIN_RULE_LIVE: {
        LendState state;
        if (!copyLendState(&state)) {

            AcquireSRWLockShared(&global_lendLock);
            memcpy(state.refusal, global_lendState.refusal, sizeof(state.refusal));
            ReleaseSRWLockShared(&global_lendLock);
        }
        const uint64_t key = currentKey();
        for (int r = 0; r < AGAIN_REFUSALS_MOST; ++r)
            if (state.refusal[r].present && state.refusal[r].key == key
                && strcmp(state.refusal[r].name, name) == 0)
                return AGAIN_NO_SLOT;
        return game;
    }
    case AGAIN_RULE_NEWSAVE: {
        LendState state;
        lendStateFor(&state);
        const LendContext* context = contextFor(&state, AGAIN_CONTEXT_NEW_SAVE,
                                                currentKey(), gameStackOf(registers), story);
        return context && kind == AGAIN_NAME_NUMBERED && number == context->slot
             ? AGAIN_NO_SLOT : fixed;
    }
    case AGAIN_RULE_DECISION_A:
    case AGAIN_RULE_DECISION_B:
        return decisionAnswerOf(rule, kind, number, story, currentKey(),
                                gameStackOf(registers));
    default:
        return fixed;
    }
}

static void answerLookup(void* registers) {
    if (!global_savesOn || (uint64_t)global_selfTestKey == currentKey()) return;
    unsigned char debugFolders = 0;
    if (!readByte(global_debugFoldersAt, &debugFolders) || debugFolders) return;
    if (global_game == AGAIN_GAME_PART_TWO
        && (loaderHookRegister(registers, LOADER_REGISTER_RBP) & 0xFFu))
        return;
    unsigned value = 0;
    if (!readDword(loaderHookRegister(registers, LOADER_REGISTER_R14), &value)) return;
    const int story = storyIndexOf((int)value);
    char name[AGAIN_NAME_BYTES];
    if (story == AGAIN_NOT_HANDLED
        || !readName(loaderHookRegister(registers, global_lookupNameRegister), name))
        return;
    int number = 0;
    const int kind = classifyName(name, story, &number);
    const int rule = ruleOfCaller(stackWordAt(registers, global_lookupReturnAt));
    const int game = (int)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RAX);
    const int answer = lookupAnswerOf(rule, name, kind, number, story, game, registers);
    if (answer != game)
        loaderHookSetRegister(registers, LOADER_REGISTER_RAX, (uint64_t)(uint32_t)answer);
}

static void lookupAnswered(void* registers, void*) {
    AGAIN_TRY { answerLookup(registers); }
    AGAIN_EXCEPT {
        if (!InterlockedExchange(&global_lookupFaulted, 1))
            writeLog("the mod's answer to the game's lookup of a save folder "
                     "faulted; the game's answer stands where it does");
    }
}


#define AGAIN_DISPLAY_TEST      0x06
#define AGAIN_DISPLAY_NO_NUMBER 0xFFFFFFFEull

static uint64_t      global_displayNumber = 0;
static uint64_t      global_paramsReturn = 0;
static volatile LONG global_displayPatched = 0;

static uint64_t displaySlotOf(uint32_t slot) {
    if (slot < AGAIN_NUMBERED) return slot;
    if (slot >= AGAIN_VIRTUAL_SLOT && slot < AGAIN_VIRTUAL_SLOT + AGAIN_EXTRAS)
        return slot - AGAIN_VIRTUAL_SLOT + AGAIN_NUMBERED;
    return AGAIN_DISPLAY_NO_NUMBER;
}

static uint64_t paramsSlotOf(uint64_t mapped) {
    uint64_t worker = 0;
    unsigned value = 0, slot = 0;
    char name[AGAIN_WORKER_NAME_BYTES];
    if (!readQword(global_saveManager + global_saveLayout->managerWorker, &worker)
        || !worker || !readDword(worker + AGAIN_WORKER_STORY, &value)
        || !readDword(worker + AGAIN_WORKER_SLOT, &slot)
        || !readMemory(worker + AGAIN_WORKER_NAME, name, sizeof(name)))
        return mapped;
    name[sizeof(name) - 1] = 0;
    const int story = storyIndexOf((int)value);
    int save = 0;
    if (story == AGAIN_NOT_HANDLED
        || classifyName(name, story, &save) != AGAIN_NAME_EXTRA)
        return mapped;
    LendState state;
    lendStateFor(&state);
    for (int l = 0; l < AGAIN_LENDS_MOST; ++l) {
        const LendRecord* lend = &state.lend[l];
        if (lend->present && lend->story == story && lend->slot == (int)slot
            && lend->save == save)
            return (uint64_t)(save - 1);
    }
    return mapped;
}

static void displayNumberAsked(void* registers, void*) {
    const uint64_t mapped =
        displaySlotOf((uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RCX));
    AGAIN_TRY {
        uint64_t slot = mapped;
        if (global_savesOn && stackWordAt(registers, 0) == global_paramsReturn)
            slot = paramsSlotOf(mapped);
        loaderHookSetRegister(registers, LOADER_REGISTER_RCX, slot);
    }
    AGAIN_EXCEPT { loaderHookSetRegister(registers, LOADER_REGISTER_RCX, mapped); }
}

static void restoreDisplayTest(void) {
    static const uint8_t jumpIfBelow[1] = { 0x76 };
    static const uint8_t jump[1] = { 0xEB };
    if (InterlockedExchange(&global_displayPatched, 0)
        && !loaderPatch((void*)(uintptr_t)(global_displayNumber + AGAIN_DISPLAY_TEST),
                        jumpIfBelow, 1, jump))
        writeLog("the loader refused to give the game's display number its own "
                 "test back; the mod's hook keeps the numbers the game's");
}

static void savesOffForSession(void) {
    InterlockedExchange(&global_savesEnded, 1);
    InterlockedExchange(&global_backupsOn, 0);
    InterlockedExchange(&global_savesOn, 0);
    restoreDisplayTest();
}


#define AGAIN_LONG_WAIT      10000ull
#define AGAIN_SHORT_WAIT     1000ull
#define AGAIN_CONDITION_WAIT 1000ull
#define AGAIN_DIALOG_QUIET   2000ull
#define AGAIN_PRESS_RECENT   30000ull
#define AGAIN_DIALOG_STALE   30000ull
#define AGAIN_DIALOG_SHOWN   2u
#define AGAIN_DIALOG_RUNNING 3u

#define AGAIN_FROM_FRAME 0
#define AGAIN_FROM_TICK  1

#define AGAIN_SAVER_JOB_FIRST 2

#define AGAIN_LEND_FAILED (-2)

#define AGAIN_KIND_OVERWRITE    1u
#define AGAIN_KIND_PAGE_LAST    2u
#define AGAIN_KIND_NO_LOOKUP    3u
#define AGAIN_KIND_BACKUP_LAST  5u

#define AGAIN_PART_TWO_ROOT_DIRECTORIES     0xA28
#define AGAIN_PART_TWO_ROOT_DIRECTORY_SET   0xA20
#define AGAIN_PART_TWO_ROOT_DIRECTORY_INDEX 0xB0D68
#define AGAIN_PART_TWO_ROOT_FIRST_DIRECTORY 5u

struct PageListCallers {
    uint32_t selecting[2];
    int      selectingCount;
    uint32_t deleting;
};

static const PageListCallers partOnePageListCallers = { { 0x0127C15Du, 0 }, 1, 0x0067DB7Cu };
static const PageListCallers partTwoPageListCallers = {
    { 0x0033D2A8u, 0x0033D2CEu }, 2, 0x01E43B4Eu };
static const PageListCallers* global_pageListCallers = nullptr;

static int       global_pageShown = 0;
static ULONGLONG global_pageShownTime = 0;
static uint64_t  global_pageDirectory = 0;
static char      global_leaveOut[AGAIN_NAME_BYTES];
static uint64_t  global_leaveOutDirectory = 0;
static ULONGLONG global_settleTime = 0;
static uint64_t  global_rootGame = 0;
static ULONGLONG global_dialogQuietSince = 0;
static uint64_t  global_saveGuiNameAt = 0;

static volatile LONG64 global_pressAcceptedTime = 0;

#define AGAIN_REPAIR_VALUES 2

struct LoadRepair {
    int       present;
    int       seen;
    ULONGLONG madeTime;
    int       count;
    uint64_t  at[AGAIN_REPAIR_VALUES];
    unsigned  value[AGAIN_REPAIR_VALUES];
};

static LoadRepair global_loadRepair;

static volatile LONG global_savesEnding = 0;

static volatile LONG global_pageFaulted = 0;
static volatile LONG global_stateFaulted = 0;
static volatile LONG global_newSaveFaulted = 0;
static volatile LONG global_startFaulted = 0;
static volatile LONG global_conditionFaulted = 0;
static volatile LONG global_syncFaulted = 0;
static volatile LONG global_startsLined = 0;

static ULONGLONG elapsedSince(ULONGLONG now, ULONGLONG then) {
    return now > then ? now - then : 0;
}

#define AGAIN_LINES_MOST      6
#define AGAIN_TICK_LINES_MOST (2 * AGAIN_LENDS_MOST + 4)
#define AGAIN_LINE_BYTES      512

struct LineList {
    int  count;
    int  most;
    char (*text)[AGAIN_LINE_BYTES];
};

static void addLine(LineList* lines, const char* format, ...) {
    if (lines->count >= lines->most) return;
    va_list arguments;
    va_start(arguments, format);
    const int written = _vsnprintf_s(lines->text[lines->count], AGAIN_LINE_BYTES,
                                     _TRUNCATE, format, arguments);
    va_end(arguments);
    if (written != 0) ++lines->count;
}

static void writeLines(const LineList* lines) {
    for (int i = 0; i < lines->count; ++i) writeLog("%s", lines->text[i]);
}

static void faultLine(volatile LONG* faulted, const char* what) {
    if (!InterlockedExchange(faulted, 1))
        writeLog("the mod's %s faulted; the game went on there as it would without "
                 "the mod", what);
}


struct SaverState {
    unsigned status;
    int      pending;
    int      requestMode;
    int      requestStory;
    int      requestSlot;
    int      jobMode;
    int      jobStory;
    int      jobSlot;
};

struct SaveSnapshot {
    uint64_t   worker;
    SaverState saver[AGAIN_SAVERS];
    int        workerRunning;
    int        workerJob;
    int        workerStory;
    int        workerSlot;
    uint64_t   reloadMask;
};

static int readSaveSnapshot(SaveSnapshot* out) {
    memset(out, 0, sizeof(*out));
    const SaveLayout* layout = global_saveLayout;
    const uint64_t manager = global_saveManager;
    int ok = readQword(manager + layout->managerWorker, &out->worker)
          && readQword(manager + layout->managerReloadMask, &out->reloadMask);
    for (int i = 0; i < AGAIN_SAVERS && ok; ++i) {
        const uint64_t saver = manager + layout->managerSavers
                             + (uint64_t)i * layout->saverBytes;
        SaverState* one = &out->saver[i];
        unsigned mode = 0, story = 0, slot = 0, jobMode = 0, jobStory = 0, jobSlot = 0;
        unsigned char pending = 0;
        ok = readDword(saver + layout->saverStatus, &one->status)
          && readByte(saver + layout->saverPending, &pending)
          && readDword(saver + layout->saverRequestMode, &mode)
          && readDword(saver + layout->saverRequestStory, &story)
          && readDword(saver + layout->saverRequestSlot, &slot)
          && readDword(saver + layout->saverJobMode, &jobMode)
          && readDword(saver + layout->saverJobStory, &jobStory)
          && readDword(saver + layout->saverJobSlot, &jobSlot);
        one->pending = pending != 0;
        one->requestMode = (int)mode;
        one->requestStory = storyIndexOf((int)story);
        one->requestSlot = (int)slot;
        one->jobMode = (int)jobMode;
        one->jobStory = storyIndexOf((int)jobStory);
        one->jobSlot = (int)jobSlot;
    }
    if (ok && out->worker) {
        unsigned job = 0, story = 0, state = 0, slot = 0;
        ok = readDword(out->worker + AGAIN_WORKER_JOB, &job)
          && readDword(out->worker + AGAIN_WORKER_STORY, &story)
          && readDword(out->worker + AGAIN_WORKER_STATE, &state)
          && readDword(out->worker + AGAIN_WORKER_SLOT, &slot);
        out->workerRunning = state == AGAIN_WORKER_RUNNING;
        out->workerJob = (int)job;
        out->workerStory = storyIndexOf((int)story);
        out->workerSlot = (int)slot;
    }
    return ok;
}

static int saverBusy(const SaverState* saver) {
    return saver->status >= AGAIN_SAVER_BUSY_FIRST && saver->status <= AGAIN_SAVER_BUSY_LAST;
}

static int saverHasJob(const SaverState* saver) {
    return saver->status >= AGAIN_SAVER_JOB_FIRST && saver->status <= AGAIN_SAVER_BUSY_LAST;
}

static int saveOrLoad(int mode) {
    return mode == AGAIN_JOB_SAVE || mode == AGAIN_JOB_LOAD;
}

static void slotUses(const SaveSnapshot* snapshot, int story, int slot, int* save, int* load) {
    *save = 0;
    *load = 0;
    for (int i = 0; i < AGAIN_SAVERS; ++i) {
        const SaverState* one = &snapshot->saver[i];
        if (one->pending && saveOrLoad(one->requestMode) && one->requestStory == story
            && one->requestSlot == slot)
            *(one->requestMode == AGAIN_JOB_SAVE ? save : load) = 1;
        if (saverHasJob(one) && saveOrLoad(one->jobMode) && one->jobStory == story
            && one->jobSlot == slot)
            *(one->jobMode == AGAIN_JOB_SAVE ? save : load) = 1;
    }
    if (snapshot->workerRunning && saveOrLoad(snapshot->workerJob)
        && snapshot->workerStory == story && snapshot->workerSlot == slot)
        *(snapshot->workerJob == AGAIN_JOB_SAVE ? save : load) = 1;
}

static int slotTouched(const SaveSnapshot* snapshot, int story, int slot) {
    for (int i = 0; i < AGAIN_SAVERS; ++i) {
        const SaverState* one = &snapshot->saver[i];
        if ((one->pending && one->requestStory == story && one->requestSlot == slot)
            || (saverBusy(one) && one->jobStory == story && one->jobSlot == slot))
            return 1;
    }
    return snapshot->workerRunning && snapshot->workerStory == story
        && snapshot->workerSlot == slot;
}

static int workerSyncing(const SaveSnapshot* snapshot) {
    return snapshot->workerRunning && snapshot->workerJob == AGAIN_JOB_SYNC;
}

static int syncUnderWay(const SaveSnapshot* snapshot) {
    const SaverState* sync = &snapshot->saver[AGAIN_SAVER_SYNC];
    return (sync->pending && sync->requestMode == AGAIN_JOB_SYNC)
        || (saverHasJob(sync) && sync->jobMode == AGAIN_JOB_SYNC) || workerSyncing(snapshot);
}

static int syncIdle(const SaveSnapshot* snapshot) {
    const SaverState* sync = &snapshot->saver[AGAIN_SAVER_SYNC];
    return !sync->pending && !saverBusy(sync);
}

static int savesIdle(const SaveSnapshot* snapshot) {
    for (int i = 0; i < AGAIN_SAVERS; ++i)
        if (snapshot->saver[i].pending || saverBusy(&snapshot->saver[i])) return 0;
    return !snapshot->workerRunning;
}


static void slotNameOf(int story, int slot, char* out) {
    formatInto(out, AGAIN_NAME_BYTES, "%s%s", saveFolderPrefix, global_gameSuffix[story][slot]);
}

static void extraNameOf(int story, int save, char* out) {
    formatInto(out, AGAIN_NAME_BYTES, "%s%s", saveFolderPrefix,
               global_extraSuffix[story][save - AGAIN_FIRST_EXTRA]);
}

static int pathPresent(const wchar_t* path, ULONGLONG* written) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    *written = 0;
    if (GetFileAttributesExW(path, GetFileExInfoStandard, &data)) {
        *written = ((ULONGLONG)data.ftLastWriteTime.dwHighDateTime << 32)
                 | data.ftLastWriteTime.dwLowDateTime;
        return 1;
    }
    const DWORD error = GetLastError();
    return error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND;
}

static int folderPresent(const char* name) {
    wchar_t path[AGAIN_PATH_CHARACTERS];
    ULONGLONG written = 0;
    return !savePathOf(global_savedataPath, name, nullptr, path) || pathPresent(path, &written);
}

#define AGAIN_STAGED_FILES  4
#define AGAIN_STAGED_COPIES 2
static const char* const stagedEndings[AGAIN_STAGED_FILES] = {
    ".save", ".save-backup", "_tmp.save", "_tmp.save-backup",
};

static int stagedFilePresent(const char* suffix, int ending, ULONGLONG* written) {
    char file[AGAIN_NAME_BYTES + 24];
    wchar_t path[AGAIN_PATH_CHARACTERS];
    *written = 0;
    return !formatInto(file, sizeof(file), "%s%s", suffix, stagedEndings[ending])
        || !savePathOf(global_gamedataPath, file, nullptr, path) || pathPresent(path, written);
}

static int stagedPresent(const char* suffix) {
    ULONGLONG written = 0;
    for (int i = 0; i < AGAIN_STAGED_FILES; ++i)
        if (stagedFilePresent(suffix, i, &written)) return 1;
    return 0;
}

static int stagedNewer(int story, int save) {
    const char* suffix = global_extraSuffix[story][save - AGAIN_FIRST_EXTRA];
    ULONGLONG staged = 0;
    for (int i = 0; i < AGAIN_STAGED_COPIES; ++i) {
        ULONGLONG written = 0;
        if (stagedFilePresent(suffix, i, &written) && written > staged) staged = written;
    }
    if (!staged) return 0;
    char name[AGAIN_NAME_BYTES];
    wchar_t path[AGAIN_PATH_CHARACTERS];
    ULONGLONG data = 0;
    extraNameOf(story, save, name);
    if (!savePathOf(global_savedataPath, name, L"USR-DATA", path)) return 0;
    return !pathPresent(path, &data) || staged > data;
}

struct SlotFacts {
    int folder[AGAIN_NUMBERED];
    int staged[AGAIN_NUMBERED];
    int targetStaged;
};

static void gatherSlotFacts(int story, int save, SlotFacts* out) {
    for (int k = 0; k < AGAIN_NUMBERED; ++k) {
        char name[AGAIN_NAME_BYTES];
        slotNameOf(story, k, name);
        out->folder[k] = folderPresent(name);
        out->staged[k] = stagedPresent(global_gameSuffix[story][k]);
    }
    out->targetStaged = stagedPresent(global_extraSuffix[story][save - AGAIN_FIRST_EXTRA]);
}

static uint64_t workerListOf(uint64_t worker) {
    const SaveLayout* layout = global_saveLayout;
    if (!worker) return 0;
    if (!layout->workerDirectoryByte) return worker + layout->workerList;
    unsigned char which = 0;
    if (!readByte(worker + layout->workerDirectoryByte, &which)) return 0;
    return worker + layout->workerList
         + (uint64_t)((int64_t)(signed char)which * (int64_t)layout->directoryBytes);
}

struct ListFacts {
    int           index[AGAIN_NUMBERED];
    unsigned char mark[AGAIN_NUMBERED];
    unsigned char exists[AGAIN_NUMBERED];
    unsigned char failed[AGAIN_NUMBERED];
    int           targetListed;
};

static int readListFacts(uint64_t list, int offered, int story, int save, ListFacts* out) {
    const SaveLayout* layout = global_saveLayout;
    memset(out, 0, sizeof(*out));
    for (int k = 0; k < AGAIN_NUMBERED; ++k) out->index[k] = -1;
    unsigned count = 0;
    if (!list
        || !readDword(list + (offered ? layout->listSelectableCount : layout->listCount), &count))
        return 0;
    if (count > layout->listMost) count = layout->listMost;
    const uint64_t names = list + (offered ? layout->listSelectableNames : layout->listNames);
    for (unsigned i = 0; i < count; ++i) {
        char name[AGAIN_LIST_NAME_BYTES];
        if (!readMemory(names + (uint64_t)i * AGAIN_LIST_NAME_BYTES, name, sizeof(name)))
            return 0;
        name[sizeof(name) - 1] = 0;
        int number = 0;
        const int kind = classifyName(name, story, &number);
        if (kind == AGAIN_NAME_NUMBERED && out->index[number] < 0) out->index[number] = (int)i;
        else if (kind == AGAIN_NAME_EXTRA && number == save) out->targetListed = 1;
    }
    if (offered) return 1;
    const uint64_t storyBytes = (uint64_t)story * AGAIN_LIST_STORY_BYTES;
    for (int k = 0; k < AGAIN_NUMBERED; ++k) {
        if (out->index[k] >= 0
            && !readByte(list + layout->listMarks + (uint64_t)out->index[k], &out->mark[k]))
            return 0;
        if (!readByte(list + layout->listExists + storyBytes + (uint64_t)k, &out->exists[k])
            || !readByte(list + layout->listFailed + storyBytes + (uint64_t)k, &out->failed[k]))
            return 0;
    }
    return 1;
}

static int extrasListed(uint64_t list, int story, int* listed) {
    const SaveLayout* layout = global_saveLayout;
    unsigned count = 0;
    if (!list || !readDword(list + layout->listCount, &count)) return 0;
    if (count > layout->listMost) count = layout->listMost;
    for (unsigned i = 0; i < count; ++i) {
        char name[AGAIN_LIST_NAME_BYTES];
        if (!readMemory(list + layout->listNames + (uint64_t)i * AGAIN_LIST_NAME_BYTES, name,
                        sizeof(name)))
            return 0;
        name[sizeof(name) - 1] = 0;
        int number = 0;
        if (classifyName(name, story, &number) == AGAIN_NAME_EXTRA)
            listed[number - AGAIN_FIRST_EXTRA] = 1;
    }
    return 1;
}

#define AGAIN_TAKEN_NAMES 5

struct TakenNames {
    int  count;
    char name[AGAIN_TAKEN_NAMES][AGAIN_NAME_BYTES];
};

static char      global_pressName[AGAIN_NAME_BYTES];
static ULONGLONG global_pressNameTime = 0;

static void readTakenNamesLocked(TakenNames* out) {
    out->count = 0;
    if (global_rootGame)
        for (int i = 0; i < 2; ++i)
            if (readName(global_rootGame + global_saveLayout->rootName[i], out->name[out->count])
                && out->name[out->count][0])
                ++out->count;
    if (global_saveGuiNameAt && readName(global_saveGuiNameAt, out->name[out->count])
        && out->name[out->count][0])
        ++out->count;
    if (global_leaveOut[0]) memcpy(out->name[out->count++], global_leaveOut, AGAIN_NAME_BYTES);
    if (global_pressName[0]
        && elapsedSince(GetTickCount64(), global_pressNameTime) < AGAIN_LONG_WAIT)
        memcpy(out->name[out->count++], global_pressName, AGAIN_NAME_BYTES);
}

static int nameTaken(const TakenNames* taken, const char* name) {
    for (int i = 0; i < taken->count; ++i)
        if (strcmp(taken->name[i], name) == 0) return 1;
    return 0;
}


static LendRecord* lendTo(int story, int save) {
    for (int l = 0; l < AGAIN_LENDS_MOST; ++l) {
        LendRecord* lend = &global_lendState.lend[l];
        if (lend->present && lend->story == story && lend->save == save) return lend;
    }
    return nullptr;
}

static LendRecord* lendAt(int story, int slot) {
    for (int l = 0; l < AGAIN_LENDS_MOST; ++l) {
        LendRecord* lend = &global_lendState.lend[l];
        if (lend->present && lend->story == story && lend->slot == slot) return lend;
    }
    return nullptr;
}

static int freeLendIndex(void) {
    for (int l = 0; l < AGAIN_LENDS_MOST; ++l)
        if (!global_lendState.lend[l].present) return l;
    return -1;
}

static int anyLend(void) {
    for (int l = 0; l < AGAIN_LENDS_MOST; ++l)
        if (global_lendState.lend[l].present) return 1;
    return 0;
}

static int publishedLendTo(int story, int save) {
    for (int l = 0; l < AGAIN_LENDS_MOST; ++l) {
        const volatile LendRecord* lend = &global_lendState.lend[l];
        if (lend->present && lend->story == story && lend->save == save) return lend->purpose;
    }
    return 0;
}

static int anyPublishedLend(void) {
    for (int l = 0; l < AGAIN_LENDS_MOST; ++l)
        if (((const volatile LendRecord*)&global_lendState.lend[l])->present) return 1;
    return 0;
}

static int startInFlightFor(int story, int slot) {
    for (int i = 0; i < AGAIN_STARTS_MOST; ++i) {
        const StartInFlight* start = &global_startInFlight[i];
        if (start->present && start->story == story && start->slot == slot) return 1;
    }
    return 0;
}

static int contextOfLend(const LendRecord* lend) {
    for (int c = 0; c < AGAIN_CONTEXTS_MOST; ++c) {
        const LendContext* one = &global_lendState.context[c];
        if (one->present && one->story == lend->story && one->slot == lend->slot
            && one->save == lend->save)
            return 1;
    }
    return 0;
}

static void takeClaim(LendRecord* lend, uint64_t key, int from) {
    lend->claim.open = 1;
    lend->claim.key = key;
    lend->claim.time = GetTickCount64();
    lend->claim.fromTick = from == AGAIN_FROM_TICK;
}

static int addContext(int kind, int from, uint64_t key, uint64_t stackTop, int story, int slot,
                      int save) {
    for (int c = 0; c < AGAIN_CONTEXTS_MOST; ++c) {
        LendContext* one = &global_lendState.context[c];
        if (one->present) continue;
        one->present = 1;
        one->kind = kind;
        one->fromTick = from == AGAIN_FROM_TICK;
        one->key = key;
        one->stackTop = stackTop;
        one->story = story;
        one->slot = slot;
        one->save = save;
        one->madeTime = GetTickCount64();
        return 1;
    }
    return 0;
}

static void refuseLookup(uint64_t key, const char* name) {
    LiveRefusal* chosen = &global_lendState.refusal[0];
    for (int r = 0; r < AGAIN_REFUSALS_MOST; ++r) {
        LiveRefusal* one = &global_lendState.refusal[r];
        if (!one->present) { chosen = one; break; }
        if (one->madeTime < chosen->madeTime) chosen = one;
    }
    chosen->present = 1;
    chosen->key = key;
    memcpy(chosen->name, name, AGAIN_NAME_BYTES);
    chosen->madeTime = GetTickCount64();
}

static void markRefusal(int story, int save) {
    RefusalMark* chosen = &global_refusalMark[0];
    for (int m = 0; m < AGAIN_REFUSAL_MARKS_MOST; ++m) {
        RefusalMark* one = &global_refusalMark[m];
        if (!one->present) { chosen = one; break; }
        if (one->madeTime < chosen->madeTime) chosen = one;
    }
    chosen->present = 1;
    chosen->story = story;
    chosen->save = save;
    chosen->madeTime = GetTickCount64();
}

static void restoreCountLocked(LendRecord* lend, uint64_t worker) {
    if (!lend->count.at) return;
    unsigned char value = 1;
    ListFacts facts;
    if (readByte(lend->count.at, &value) && !value
        && readListFacts(workerListOf(worker), 0, lend->story, 0, &facts)
        && facts.index[lend->slot] >= 0)
        writeByte(lend->count.at, lend->count.held);
    lend->count.at = 0;
}

static void endContextsOf(const LendRecord* lend) {
    for (int c = 0; c < AGAIN_CONTEXTS_MOST; ++c) {
        LendContext* one = &global_lendState.context[c];
        if (one->present && one->story == lend->story && one->slot == lend->slot
            && one->save == lend->save)
            memset(one, 0, sizeof(*one));
    }
}

#define AGAIN_WHY_FOUND           0
#define AGAIN_WHY_SAVES_OFF       1
#define AGAIN_WHY_SAVES_ENDED     2
#define AGAIN_WHY_PATHS_UNKNOWN   3
#define AGAIN_WHY_DEBUG_FOLDERS   4
#define AGAIN_WHY_DEBUG_UNREAD    5
#define AGAIN_WHY_LENDS_FULL      6
#define AGAIN_WHY_MANAGER_UNREAD  7
#define AGAIN_WHY_WORKER_MISSING  8
#define AGAIN_WHY_TARGET_STAGED   9
#define AGAIN_WHY_LIST_UNREAD     10
#define AGAIN_WHY_NOTHING_LISTED  11
#define AGAIN_WHY_TARGET_UNLISTED 12
#define AGAIN_WHY_NONE_USABLE     13
#define AGAIN_WHY_NUMBER_TAKEN    14
#define AGAIN_WHY_TABLE_CHANGED   15
#define AGAIN_WHY_LEND_LOST       16
#define AGAIN_WHY_ALL_USED        17
#define AGAIN_WHY_TARGET_CARRIED  18
#define AGAIN_WHYS                19

#define AGAIN_PASSED_CARRYING  0
#define AGAIN_PASSED_STAGED    1
#define AGAIN_PASSED_JOB       2
#define AGAIN_PASSED_STARTING  3
#define AGAIN_PASSED_RELOADING 4
#define AGAIN_PASSED_NAMED     5
#define AGAIN_PASSED_MARKED    6
#define AGAIN_PASSED_OWN       7
#define AGAIN_PASSED_NO_FOLDER 8
#define AGAIN_PASSED_UNLISTED  9
#define AGAIN_PASSED_ABSENT    10
#define AGAIN_PASSED_OFF_PAGE  11
#define AGAIN_PASSED_KINDS     12

#define AGAIN_LIST_WAIT_MOST 500ull
#define AGAIN_LIST_WAIT_STEP 10u

struct LendWhy {
    int reason;
    int passed[AGAIN_PASSED_KINDS];
    int lentNumbers;
};

static const char* const lendWhyWords[AGAIN_WHYS] = {
    "",
    "saves 21 to 50 were not on",
    "saves 21 to 50 had ended for this session",
    "the game's save folders were not yet known to the mod",
    "the game's debug save folders were on",
    "the game's debug switch of its save folders could not be read",
    "the mod was already following eight saves carried by the game's numbers",
    "the game's save manager could not be read",
    "the game's save worker was not in place",
    "its copy waited in the game's staging folder while a sync of the game's saves was under way",
    "the game's list of saves could not be read",
    "the game's list of saves held none of Save Games 1 to 20",
    "it was not in the game's list of saves, and only numbers without a save were free",
    "no number of Save Games 1 to 20 could carry it at that moment",
    "the number the mod chose was taken by the game before the mod could lend it",
    "the game's table of save folders was changed by something other than the mod",
    "the number it was lent was given back twice before the game could use it",
    "Save Games 1 to 50 are all in use",
    "it was already carried by a number for another save or load",
};

static const char* const passedWords[AGAIN_PASSED_KINDS][2] = {
    { "was carrying another save", "were carrying other saves" },
    { "had a copy waiting in the game's staging folder",
      "had copies waiting in the game's staging folder" },
    { "was in the game's save jobs", "were in the game's save jobs" },
    { "was being started by the game's save manager",
      "were being started by the game's save manager" },
    { "was being loaded again by the game", "were being loaded again by the game" },
    { "was a save the game was acting on", "were saves the game was acting on" },
    { "held the playthrough's mark", "held the playthrough's mark" },
    { "was the playthrough's own save", "were the playthrough's own saves" },
    { "had no folder", "had no folder" },
    { "was not in the game's list of saves", "were not in the game's list of saves" },
    { "was listed as missing or failed", "were listed as missing or failed" },
    { "was not on the save page", "were not on the save page" },
};

static void whyWords(const LendWhy* why, char* out, size_t room) {
    const int reason = why->reason >= 0 && why->reason < AGAIN_WHYS ? why->reason
                                                                    : AGAIN_WHY_NONE_USABLE;
    formatInto(out, room, "%s", lendWhyWords[reason]);
    if (reason != AGAIN_WHY_NONE_USABLE && reason != AGAIN_WHY_TARGET_UNLISTED) return;
    int listed = 0;
    for (int p = 0; p < AGAIN_PASSED_KINDS; ++p) {
        const int count = why->passed[p];
        if (!count) continue;
        const size_t used = strlen(out);
        if (used + 2 >= room) return;
        _snprintf_s(out + used, room - used, _TRUNCATE, "%s%d %s", listed ? ", " : ": ", count,
                    passedWords[p][count == 1 ? 0 : 1]);
        ++listed;
    }
}

static int saveListCause(const LendWhy* why) {
    return why->reason == AGAIN_WHY_WORKER_MISSING || why->reason == AGAIN_WHY_LIST_UNREAD
        || why->reason == AGAIN_WHY_NOTHING_LISTED || why->reason == AGAIN_WHY_TARGET_UNLISTED
        || (why->reason == AGAIN_WHY_NONE_USABLE && why->passed[AGAIN_PASSED_UNLISTED] > 0);
}

static int syncClearsCause(const LendWhy* why) {
    SaveSnapshot snapshot;
    return saveListCause(why) && readSaveSnapshot(&snapshot) && workerSyncing(&snapshot);
}

static int clearsByItself(const LendWhy* why) {
    if (why->reason == AGAIN_WHY_WORKER_MISSING) return 0;
    if (saveListCause(why)) return 1;
    switch (why->reason) {
    case AGAIN_WHY_TARGET_STAGED:
    case AGAIN_WHY_LENDS_FULL:
    case AGAIN_WHY_NUMBER_TAKEN:
    case AGAIN_WHY_LEND_LOST:
        return 1;
    case AGAIN_WHY_NONE_USABLE:
        return why->lentNumbers > 0 || why->passed[AGAIN_PASSED_STAGED] > 0
            || why->passed[AGAIN_PASSED_JOB] > 0 || why->passed[AGAIN_PASSED_STARTING] > 0
            || why->passed[AGAIN_PASSED_RELOADING] > 0;
    default:
        return 0;
    }
}

static int lastingBlock(void) {
    unsigned char debugFolders = 1;
    if (global_savesEnding || global_savesEnded) return AGAIN_WHY_SAVES_ENDED;
    if (!global_savesOn) return AGAIN_WHY_SAVES_OFF;
    if (!readByte(global_debugFoldersAt, &debugFolders)) return AGAIN_WHY_DEBUG_UNREAD;
    if (debugFolders) return AGAIN_WHY_DEBUG_FOLDERS;
    return AGAIN_WHY_FOUND;
}

static int lendBlocked(void) {
    const int lasting = lastingBlock();
    if (lasting != AGAIN_WHY_FOUND) return lasting;
    if (!global_pathsKnown) return AGAIN_WHY_PATHS_UNKNOWN;
    if (freeLendIndex() < 0) return AGAIN_WHY_LENDS_FULL;
    return AGAIN_WHY_FOUND;
}

struct SlotCounts {
    int strict;
    int loose;
    int used;
    int relaxedUsable;
};

static int usableSlots(int story, int save, int from, int relaxedAllowed, int ownSlot,
                       const SlotFacts* facts, int* first, int* relaxed, SlotCounts* counts,
                       LendWhy* why) {
    *first = -1;
    *relaxed = 0;
    if (counts) memset(counts, 0, sizeof(*counts));
    LendWhy unused;
    if (!why) why = &unused;
    memset(why, 0, sizeof(*why));
    why->reason = lendBlocked();
    if (why->reason != AGAIN_WHY_FOUND) return 0;
    SaveSnapshot snapshot;
    if (!readSaveSnapshot(&snapshot)) {
        why->reason = AGAIN_WHY_MANAGER_UNREAD;
        return 0;
    }
    if (!snapshot.worker) {
        why->reason = AGAIN_WHY_WORKER_MISSING;
        return 0;
    }
    if (facts->targetStaged
        && (workerSyncing(&snapshot) || (from == AGAIN_FROM_FRAME && !syncIdle(&snapshot)))) {
        why->reason = AGAIN_WHY_TARGET_STAGED;
        return 0;
    }
    ListFacts full, page;
    const int pageChecked = global_pageShown && global_pageDirectory;
    if (!readListFacts(workerListOf(snapshot.worker), 0, story, save, &full)
        || (pageChecked && !readListFacts(global_pageDirectory, 1, story, save, &page))) {
        why->reason = AGAIN_WHY_LIST_UNREAD;
        return 0;
    }
    TakenNames taken;
    readTakenNamesLocked(&taken);
    int strict = 0, loose = 0, firstLoose = -1, used = 0, listed = 0;
    for (int k = 0; k < AGAIN_NUMBERED; ++k) {
        uint64_t held = 0;
        char name[AGAIN_NAME_BYTES];
        slotNameOf(story, k, name);
        if (full.exists[k] && !full.failed[k]) ++used;
        if (full.index[k] >= 0) ++listed;
        int passed = -1;
        if (!readQword(tableEntryAt(story, k), &held) || held != global_gamePointer[story][k]
            || lendAt(story, k))
            passed = AGAIN_PASSED_CARRYING;
        else if (facts->staged[k]) passed = AGAIN_PASSED_STAGED;
        else if (slotTouched(&snapshot, story, k)) passed = AGAIN_PASSED_JOB;
        else if (startInFlightFor(story, k)) passed = AGAIN_PASSED_STARTING;
        else if ((snapshot.reloadMask >> k) & 1) passed = AGAIN_PASSED_RELOADING;
        else if (nameTaken(&taken, name)) passed = AGAIN_PASSED_NAMED;
        else if (full.index[k] >= 0 && full.mark[k]) passed = AGAIN_PASSED_MARKED;
        else if (k == ownSlot) passed = AGAIN_PASSED_OWN;
        if (passed >= 0) {
            ++why->passed[passed];
            if (passed == AGAIN_PASSED_CARRYING && lendAt(story, k)) ++why->lentNumbers;
            continue;
        }
        if (facts->folder[k] && full.index[k] >= 0 && full.exists[k] == 1 && !full.failed[k]
            && (!pageChecked || page.index[k] >= 0)) {
            if (!strict++) *first = k;
        } else if (!facts->folder[k]) {
            if (!loose++) firstLoose = k;
            ++why->passed[AGAIN_PASSED_NO_FOLDER];
        } else if (full.index[k] < 0) {
            ++why->passed[AGAIN_PASSED_UNLISTED];
        } else if (full.exists[k] != 1 || full.failed[k]) {
            ++why->passed[AGAIN_PASSED_ABSENT];
        } else {
            ++why->passed[AGAIN_PASSED_OFF_PAGE];
        }
    }
    if (counts) {
        counts->strict = strict;
        counts->loose = loose;
        counts->used = used;
        counts->relaxedUsable = relaxedAllowed && full.targetListed;
    }
    if (strict) return strict;
    if (relaxedAllowed && full.targetListed && loose) {
        *first = firstLoose;
        *relaxed = 1;
        return loose;
    }
    why->reason = !listed ? AGAIN_WHY_NOTHING_LISTED
                : relaxedAllowed && loose && !full.targetListed ? AGAIN_WHY_TARGET_UNLISTED
                : AGAIN_WHY_NONE_USABLE;
    return 0;
}

static int lendSlot(int story, int save, int slot, int purpose, uint64_t key, int from,
                    int targetStaged, LineList* lines, LendWhy* why) {
    const int index = freeLendIndex();
    if (index < 0) {
        if (why) why->reason = AGAIN_WHY_LENDS_FULL;
        return AGAIN_NO_SLOT;
    }
    const uint64_t at = tableEntryAt(story, slot);
    const uint64_t game = global_gamePointer[story][slot];
    const uint64_t mine = modPointerOf(story, save);
    LendRecord* lend = &global_lendState.lend[index];
    int answer = AGAIN_NO_SLOT;
    beginLendChange();
    AGAIN_TRY {
        SaveSnapshot snapshot;
        uint64_t held = 0;
        if (readSaveSnapshot(&snapshot) && readQword(at, &held) && held == game
            && !lendTo(story, save) && !lendAt(story, slot)
            && !slotTouched(&snapshot, story, slot) && !startInFlightFor(story, slot)
            && !((snapshot.reloadMask >> slot) & 1)) {
            memset(lend, 0, sizeof(*lend));
            lend->present = 1;
            lend->story = story;
            lend->slot = slot;
            lend->save = save;
            lend->purpose = purpose;
            lend->madeTime = GetTickCount64();
            takeClaim(lend, key, from);
            if ((uint64_t)InterlockedCompareExchange64((volatile LONG64*)(uintptr_t)at,
                                                       (LONG64)mine, (LONG64)game) == game) {
                answer = slot;
            } else {
                memset(lend, 0, sizeof(*lend));
                answer = AGAIN_LEND_FAILED;
            }
        }
    }
    AGAIN_EXCEPT {
        if (answer < 0) memset(lend, 0, sizeof(*lend));
    }
    endLendChange();
    if (why && answer < 0)
        why->reason = answer == AGAIN_LEND_FAILED ? AGAIN_WHY_TABLE_CHANGED
                                                  : AGAIN_WHY_NUMBER_TAKEN;
    if (answer == AGAIN_LEND_FAILED) {
        InterlockedExchange(&global_savesEnding, 1);
        addLine(lines, "the game's table of save folders of %s was changed by something "
                "other than the mod at Save Game %d's number, so Save Game %d was not "
                "carried there; saves 21 to 50 end for this session once no save is "
                "carried", storyNameOf(story), slot + 1, save);
    } else if (answer >= 0 && targetStaged) {
        SaveSnapshot after;
        if (readSaveSnapshot(&after) && workerSyncing(&after))
            addLine(lines, "a sync of the game's saves began while Save Game %d of %s was "
                    "given Save Game %d's number; it keeps that number until the sync has "
                    "ended", save, storyNameOf(story), slot + 1);
    }
    return answer;
}

static void giveBackLocked(LendRecord* lend, uint64_t worker, LineList* lines) {
    const uint64_t at = tableEntryAt(lend->story, lend->slot);
    const uint64_t mine = modPointerOf(lend->story, lend->save);
    if ((uint64_t)InterlockedCompareExchange64(
            (volatile LONG64*)(uintptr_t)at,
            (LONG64)global_gamePointer[lend->story][lend->slot], (LONG64)mine) != mine) {
        addLine(lines, "the game's table of save folders of %s did not hold Save Game %d "
                "at Save Game %d's number when the mod gave the number back; the table "
                "was left as it was found", storyNameOf(lend->story), lend->save,
                lend->slot + 1);
    } else {
        const uint64_t bit = 1ull << lend->slot;
        const uint64_t before = (uint64_t)InterlockedAnd64(
            (volatile LONG64*)(uintptr_t)(global_saveManager
                                          + global_saveLayout->managerReloadMask),
            (LONG64)~bit);
        if (before & bit)
            addLine(lines, "the game's second try at loading Save Game %d of %s was "
                    "dropped, since its number was given back", lend->save,
                    storyNameOf(lend->story));
        restoreCountLocked(lend, worker);
    }
    endContextsOf(lend);
    for (int m = 0; m < AGAIN_REFUSAL_MARKS_MOST; ++m) {
        RefusalMark* mark = &global_refusalMark[m];
        if (mark->present && mark->story == lend->story && mark->save == lend->save)
            memset(mark, 0, sizeof(*mark));
    }
    memset(lend, 0, sizeof(*lend));
}

static int reservationMovable(const LendRecord* lend, const SaveSnapshot* snapshot) {
    return lend->purpose == AGAIN_PURPOSE_RESERVATION && !lend->saveInUse && !lend->syncOwed
        && !snapshot->workerRunning && !slotTouched(snapshot, lend->story, lend->slot)
        && !startInFlightFor(lend->story, lend->slot);
}

static int lendDone(const LendRecord* lend, const SaveSnapshot* snapshot) {
    return lend->purpose != AGAIN_PURPOSE_RECOVERY && !lend->claim.open && !lend->saveInUse
        && !lend->syncOwed && !snapshot->workerRunning
        && !slotTouched(snapshot, lend->story, lend->slot)
        && !startInFlightFor(lend->story, lend->slot) && !contextOfLend(lend);
}

static void pageShownLocked(void) {
    global_pageShown = 1;
    global_pageShownTime = GetTickCount64();
    global_dialogQuietSince = 0;
}

static void keepLoadSlotsLocked(void) {
    const SaveLayout* layout = global_saveLayout;
    LoadRepair* repair = &global_loadRepair;
    memset(repair, 0, sizeof(*repair));
    uint64_t at[AGAIN_REPAIR_VALUES] = { global_saveManager + layout->managerLoadedSlot, 0 };
    if (global_game == AGAIN_GAME_PART_ONE)
        at[1] = global_saveManager + layout->managerAutosaveSlot;
    for (int i = 0; i < AGAIN_REPAIR_VALUES && at[i]; ++i) {
        if (!readDword(at[i], &repair->value[repair->count])) continue;
        repair->at[repair->count++] = at[i];
    }
    repair->present = repair->count > 0;
    repair->madeTime = GetTickCount64();
}

static int lendLocked(int story, int save, int purpose, uint64_t key, int from,
                      int relaxedAllowed, int ownSlot, const SlotFacts* facts, int* again,
                      LineList* lines, LendWhy* why) {
    LendRecord* lend = lendTo(story, save);
    if (lend) {
        beginLendChange();
        takeClaim(lend, key, from);
        lend->purpose = purpose;
        endLendChange();
        return lend->slot;
    }
    if (!facts) {
        *again = 1;
        return AGAIN_NO_SLOT;
    }
    int first = -1, relaxed = 0;
    if (!usableSlots(story, save, from, relaxedAllowed, ownSlot, facts, &first, &relaxed,
                     nullptr, why))
        return AGAIN_NO_SLOT;
    return lendSlot(story, save, first, purpose, key, from, facts->targetStaged, lines, why);
}

static int lendForAction(int story, int save, int purpose, uint64_t key, int from,
                         int relaxedAllowed, int ownSlot, LineList* lines, LendWhy* why) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        SlotFacts facts;
        const int gathered = !publishedLendTo(story, save);
        if (gathered) gatherSlotFacts(story, save, &facts);
        int slot = AGAIN_NO_SLOT, again = 0;
        memset(why, 0, sizeof(*why));
        AcquireSRWLockExclusive(&global_lendLock);
        AGAIN_TRY {
            slot = lendLocked(story, save, purpose, key, from, relaxedAllowed, ownSlot,
                              gathered ? &facts : nullptr, &again, lines, why);
        }
        AGAIN_EXCEPT {
            slot = AGAIN_NO_SLOT;
            why->reason = AGAIN_WHY_MANAGER_UNREAD;
        }
        ReleaseSRWLockExclusive(&global_lendLock);
        if (!again) return slot;
    }
    why->reason = AGAIN_WHY_LEND_LOST;
    return AGAIN_NO_SLOT;
}


static void workerStarted(void*, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY { InterlockedExchange(&global_workerThread, (LONG)GetCurrentThreadId()); }
    AGAIN_EXCEPT {}
}

static void newGamePlusPageOpened(void);
static int newGamePlusListStory(void);
static int newGamePlusListAnySave(void);
static int completedKnown(const char* name, const char* suffix, int anySave);
static const char* suffixOfFolder(const char* folder, int story);

static void pageListing(void* registers) {
    const PageListCallers* callers = global_pageListCallers;
    const uint64_t back = stackWordAt(registers, 0) - global_moduleBase;
    int selecting = 0;
    for (int i = 0; i < callers->selectingCount; ++i)
        if (back == callers->selecting[i]) selecting = 1;
    if (!selecting && back != callers->deleting) return;
    const uint64_t directory = loaderHookRegister(registers, LOADER_REGISTER_RDX);
    const uint64_t leaveOutAt = loaderHookRegister(registers, LOADER_REGISTER_R9);
    char leaveOut[AGAIN_NAME_BYTES];
    leaveOut[0] = 0;
    if (leaveOutAt) readName(leaveOutAt, leaveOut);
    uint64_t root = 0;
    if (selecting && global_game == AGAIN_GAME_PART_TWO && global_rootGameGetter) {
        AGAIN_TRY { root = ((RootGameGetter)(uintptr_t)global_rootGameGetter)(); }
        AGAIN_EXCEPT { root = 0; }
    }
    AcquireSRWLockExclusive(&global_lendLock);
    AGAIN_TRY {
        memcpy(global_leaveOut, leaveOut, sizeof(global_leaveOut));
        global_leaveOutDirectory = directory;
        if (selecting) {
            pageShownLocked();
            global_pageDirectory = directory;
            global_settleTime = global_pageShownTime;
            if (global_game == AGAIN_GAME_PART_ONE)
                global_rootGame = directory - global_saveLayout->rootPage;
            else if (root)
                global_rootGame = root;
            beginLendChange();
            for (int l = 0; l < AGAIN_LENDS_MOST; ++l) {
                LendRecord* lend = &global_lendState.lend[l];
                if (lend->present && lend->purpose == AGAIN_PURPOSE_RESERVATION)
                    lend->claim.open = 0;
            }
            endLendChange();
        }
    }
    AGAIN_EXCEPT {}
    ReleaseSRWLockExclusive(&global_lendLock);
    if (selecting) newGamePlusPageOpened();
}

static void pageListAsked(void* registers, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY { pageListing(registers); }
    AGAIN_EXCEPT { faultLine(&global_pageFaulted, "work at the save page's list request"); }
}

static int rootPrefixOf(uint64_t root, unsigned char* prefix) {
    unsigned set = 0, index = 0;
    if (!readDword(root + AGAIN_PART_TWO_ROOT_DIRECTORY_SET, &set)) return 0;
    uint64_t directory = root + AGAIN_PART_TWO_ROOT_DIRECTORIES;
    if (set != AGAIN_PART_TWO_ROOT_FIRST_DIRECTORY) {
        if (!readDword(root + AGAIN_PART_TWO_ROOT_DIRECTORY_INDEX, &index)) return 0;
        directory += (uint64_t)((int64_t)(int32_t)index
                                * (int64_t)global_saveLayout->directoryBytes);
    }
    return readByte(directory, prefix);
}

#define AGAIN_SAVE_NAME_BYTES 64
#define AGAIN_CHOICE_PARTS    5

struct SelectStart {
    int      present;
    int      converted;
    unsigned choice;
    unsigned areaMode;
    int      chapter;
    int      entry;
    uint64_t task;
};

struct ChoiceCopy {
    int         held;
    uint32_t    difficulty;
    uint32_t    part[AGAIN_CHOICE_PARTS];
    SelectStart select;
};

struct PendingLoad {
    int        phase;
    int        story;
    int        slot;
    int        anySave;
    char       folder[AGAIN_NAME_BYTES];
    char       saveName[AGAIN_SAVE_NAME_BYTES];
    ULONGLONG  time;
    ChoiceCopy choices;
};

struct DeferredLoad {
    int         present;
    int         story;
    int         slot;
    int         save;
    int         carried;
    int         purpose;
    LendWhy     why;
    uint64_t    root;
    char        name[AGAIN_NAME_BYTES];
    ULONGLONG   madeTime;
    PendingLoad asked;
};

static DeferredLoad global_deferredLoad;

static int deferredLoadPossible(void);
static int newGamePlusLoadAsked(const char* name, PendingLoad* asked);
static void newGamePlusLoadPutOff(const PendingLoad* asked);
static void newGamePlusLoadUnstarted(const PendingLoad* asked, LineList* lines);

static const char* carriedWorkOf(int purpose) {
    switch (purpose) {
    case AGAIN_PURPOSE_LENS:
    case AGAIN_PURPOSE_RESERVATION:
        return "whose automatic backup was still being written into its folder";
    case AGAIN_PURPOSE_RECOVERY:
        return "which was still being written into its folder from the game's staging folder";
    case AGAIN_PURPOSE_LOAD:
        return "which was still being loaded";
    default:
        return "which was still being saved";
    }
}

static void waitWords(ULONGLONG waited, char* out, size_t room) {
    if (waited) formatInto(out, room, "; the mod had waited %u ms for the game's list of saves",
                           (unsigned)waited);
    else out[0] = 0;
}

static void numberedEntered(int story, int slot, int saving, const char* name, uint64_t root,
                            LineList* lines) {
    int carried = 0, purpose = 0, deferred = 0;
    PendingLoad asked = {};
    const int boxLoad = !saving && newGamePlusLoadAsked(name, &asked);
    AcquireSRWLockExclusive(&global_lendLock);
    AGAIN_TRY {
        LendRecord* lend = lendAt(story, slot);
        SaveSnapshot snapshot;
        if (lend && readSaveSnapshot(&snapshot)
            && (reservationMovable(lend, &snapshot) || lendDone(lend, &snapshot))) {
            beginLendChange();
            giveBackLocked(lend, snapshot.worker, lines);
            endLendChange();
            lend = nullptr;
        }
        if (lend) {
            carried = lend->save;
            purpose = lend->purpose;
            if (!saving) {
                keepLoadSlotsLocked();
                if (deferredLoadPossible()) {
                    DeferredLoad* later = &global_deferredLoad;
                    memset(later, 0, sizeof(*later));
                    later->present = 1;
                    later->story = story;
                    later->slot = slot;
                    later->carried = carried;
                    later->purpose = purpose;
                    later->root = root;
                    memcpy(later->name, name, AGAIN_NAME_BYTES);
                    later->madeTime = GetTickCount64();
                    later->asked = asked;
                    deferred = 1;
                }
            }
        }
    }
    AGAIN_EXCEPT {}
    ReleaseSRWLockExclusive(&global_lendLock);
    if (deferred && boxLoad) newGamePlusLoadPutOff(&asked);
    if (carried && !deferred)
        addLine(lines, "Save Game %d of %s was not %s, since its number was carrying Save "
                "Game %d, %s", slot + 1, storyNameOf(story), saving ? "saved" : "loaded",
                carried, carriedWorkOf(purpose));
}

static void extraEntered(int story, int save, const char* name, int saving, uint64_t key,
                         uint64_t root, LineList* lines) {
    if (saving) {
        int marked = 0;
        AcquireSRWLockExclusive(&global_lendLock);
        AGAIN_TRY {
            const ULONGLONG now = GetTickCount64();
            for (int m = 0; m < AGAIN_REFUSAL_MARKS_MOST && !marked; ++m) {
                RefusalMark* mark = &global_refusalMark[m];
                if (!mark->present || mark->story != story || mark->save != save) continue;
                const int fresh = elapsedSince(now, mark->madeTime) < AGAIN_LONG_WAIT;
                memset(mark, 0, sizeof(*mark));
                if (!fresh) continue;
                beginLendChange();
                refuseLookup(key, name);
                endLendChange();
                marked = 1;
            }
        }
        AGAIN_EXCEPT {}
        ReleaseSRWLockExclusive(&global_lendLock);
        if (marked) {
            addLine(lines, "the new save was not made, since the game's free number was "
                    "carrying Save Game %d of %s at that moment", save, storyNameOf(story));
            return;
        }
    }
    LendWhy why;
    const ULONGLONG started = GetTickCount64();
    ULONGLONG waited = 0;
    int slot = AGAIN_NO_SLOT, slept = 0;
    for (;;) {
        slot = lendForAction(story, save, saving ? AGAIN_PURPOSE_SAVE : AGAIN_PURPOSE_LOAD, key,
                             AGAIN_FROM_FRAME, 1, AGAIN_NO_SLOT, lines, &why);
        const ULONGLONG spent = elapsedSince(GetTickCount64(), started);
        if (slot >= 0 || slot == AGAIN_LEND_FAILED || spent >= AGAIN_LIST_WAIT_MOST
            || !syncClearsCause(&why)) {
            waited = slept ? spent : 0;
            break;
        }
        Sleep(AGAIN_LIST_WAIT_STEP);
        slept = 1;
    }
    if (slot >= 0) return;
    PendingLoad asked = {};
    const int boxLoad = !saving && newGamePlusLoadAsked(name, &asked);
    int deferred = 0;
    if (!saving) {
        AcquireSRWLockExclusive(&global_lendLock);
        AGAIN_TRY {
            keepLoadSlotsLocked();
            if (slot == AGAIN_NO_SLOT && deferredLoadPossible() && clearsByItself(&why)) {
                DeferredLoad* later = &global_deferredLoad;
                memset(later, 0, sizeof(*later));
                later->present = 1;
                later->story = story;
                later->slot = AGAIN_NO_SLOT;
                later->save = save;
                later->why = why;
                later->root = root;
                memcpy(later->name, name, AGAIN_NAME_BYTES);
                later->madeTime = GetTickCount64();
                later->asked = asked;
                deferred = 1;
            }
        }
        AGAIN_EXCEPT {}
        ReleaseSRWLockExclusive(&global_lendLock);
    }
    if (deferred && boxLoad) newGamePlusLoadPutOff(&asked);
    if (slot == AGAIN_NO_SLOT && !deferred) {
        char words[AGAIN_LINE_BYTES], wait[96];
        whyWords(&why, words, sizeof(words));
        waitWords(waited, wait, sizeof(wait));
        addLine(lines, "Save Game %d of %s was not %s, since %s%s", save, storyNameOf(story),
                saving ? "saved" : "loaded", words, wait);
    }
}

static void stateEntered(void* registers, int saving) {
    const SaveLayout* layout = global_saveLayout;
    uint64_t root = 0;
    if (!readQword(loaderHookRegister(registers, LOADER_REGISTER_RCX) + 8, &root) || !root)
        return;
    unsigned kind = 0;
    if (saving && !readDword(root + layout->rootKind, &kind)) return;
    const int looksUp = !saving || kind < AGAIN_KIND_NO_LOOKUP || kind > AGAIN_KIND_BACKUP_LAST;
    const uint32_t nameAt = layout->rootName[saving && kind == AGAIN_KIND_OVERWRITE ? 1 : 0];
    const int endsPage = !saving || kind <= AGAIN_KIND_PAGE_LAST;
    const uint64_t key = currentKey();
    AcquireSRWLockExclusive(&global_lendLock);
    AGAIN_TRY {
        global_rootGame = root;
        if (endsPage) global_pageShown = 0;
        beginLendChange();
        for (int r = 0; r < AGAIN_REFUSALS_MOST; ++r)
            if (global_lendState.refusal[r].present && global_lendState.refusal[r].key == key)
                memset(&global_lendState.refusal[r], 0, sizeof(LiveRefusal));
        endLendChange();
    }
    AGAIN_EXCEPT {}
    ReleaseSRWLockExclusive(&global_lendLock);
    if (!looksUp || !global_savesOn) return;
    if (global_game == AGAIN_GAME_PART_TWO) {
        unsigned char prefix = 1;
        if (!rootPrefixOf(root, &prefix) || prefix) return;
    }
    unsigned value = 0;
    char name[AGAIN_NAME_BYTES];
    if (!readDword(global_saveStoryNowAt, &value)) return;
    const int story = storyIndexOf((int)value);
    if (story == AGAIN_NOT_HANDLED || !readName(root + nameAt, name)) return;
    int number = 0;
    const int nameKind = classifyName(name, story, &number);
    if (saving && (nameKind == AGAIN_NAME_NUMBERED || nameKind == AGAIN_NAME_EXTRA))
        carryDropped();
    char lineText[AGAIN_LINES_MOST][AGAIN_LINE_BYTES];
    LineList lines = { 0, AGAIN_LINES_MOST, lineText };
    DeferredLoad dropped = {};
    AcquireSRWLockExclusive(&global_lendLock);
    AGAIN_TRY {
        if (strcmp(global_pressName, name) == 0) memset(global_pressName, 0, AGAIN_NAME_BYTES);
        if (global_deferredLoad.present) {
            dropped = global_deferredLoad;
            memset(&global_deferredLoad, 0, sizeof(global_deferredLoad));
        }
    }
    AGAIN_EXCEPT {}
    ReleaseSRWLockExclusive(&global_lendLock);
    if (dropped.present && dropped.save) {
        char words[AGAIN_LINE_BYTES];
        whyWords(&dropped.why, words, sizeof(words));
        addLine(&lines, "Save Game %d of %s was not loaded, since %s, and another save or load "
                "began before a number could carry it", dropped.save,
                storyNameOf(dropped.story), words);
    } else if (dropped.present) {
        addLine(&lines, "Save Game %d of %s was not loaded, since its number was carrying Save "
                "Game %d, %s, and another save or load began before it was done",
                dropped.slot + 1, storyNameOf(dropped.story), dropped.carried,
                carriedWorkOf(dropped.purpose));
    }
    if (dropped.present) newGamePlusLoadUnstarted(&dropped.asked, &lines);
    if (nameKind == AGAIN_NAME_NUMBERED)
        numberedEntered(story, number, saving, name, root, &lines);
    else if (nameKind == AGAIN_NAME_EXTRA)
        extraEntered(story, number, name, saving, key, root, &lines);
    writeLines(&lines);
}

static void newGamePlusLoadingEntered(void* registers);
static void newGamePlusStartSeen(void* registers);

static void savingEntered(void* registers, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY { stateEntered(registers, 1); }
    AGAIN_EXCEPT { faultLine(&global_stateFaulted, "work at the start of a save or load"); }
}

static void loadingEntered(void* registers, void*) {
    carryLoading();
    if (!global_savesPlaced) return;
    AGAIN_TRY { stateEntered(registers, 0); }
    AGAIN_EXCEPT { faultLine(&global_stateFaulted, "work at the start of a save or load"); }
    newGamePlusLoadingEntered(registers);
}

static int firstFreeExtra(int story, uint64_t list, int reservedFree) {
    int listed[AGAIN_EXTRAS] = {};
    if (!extrasListed(list, story, listed)) return -1;
    for (int i = 0; i < AGAIN_EXTRAS; ++i) {
        const int save = AGAIN_FIRST_EXTRA + i;
        const int lent = publishedLendTo(story, save);
        char name[AGAIN_NAME_BYTES];
        extraNameOf(story, save, name);
        if (!listed[i] && (!lent || (reservedFree && lent == AGAIN_PURPOSE_RESERVATION))
            && !folderPresent(name) && !stagedPresent(global_extraSuffix[story][i]))
            return save;
    }
    return -1;
}

static void newSaveNaming(void* registers) {
    const uint64_t key = currentKey();
    const uint64_t top = gameStackOf(registers);
    AcquireSRWLockExclusive(&global_lendLock);
    AGAIN_TRY {
        beginLendChange();
        for (int c = 0; c < AGAIN_CONTEXTS_MOST; ++c) {
            LendContext* one = &global_lendState.context[c];
            if (one->present && one->kind == AGAIN_CONTEXT_NEW_SAVE && one->key == key)
                memset(one, 0, sizeof(*one));
        }
        endLendChange();
    }
    AGAIN_EXCEPT {}
    ReleaseSRWLockExclusive(&global_lendLock);
    if (!global_savesOn) return;
    const uint64_t list = loaderHookRegister(registers, LOADER_REGISTER_RCX);
    unsigned value = 0;
    if (global_game == AGAIN_GAME_PART_TWO) {
        unsigned char prefix = 1;
        if (!readByte(list, &prefix) || prefix) return;
    }
    if (!readDword(loaderHookRegister(registers, LOADER_REGISTER_RDX), &value)) return;
    const int story = storyIndexOf((int)value);
    ListFacts offered;
    if (story == AGAIN_NOT_HANDLED || !readListFacts(list, 1, story, 0, &offered)) return;
    int freeSlot = -1;
    for (int j = 0; j < AGAIN_NUMBERED && freeSlot < 0; ++j)
        if (offered.index[j] < 0) freeSlot = j;
    char lineText[AGAIN_LINES_MOST][AGAIN_LINE_BYTES];
    LineList lines = { 0, AGAIN_LINES_MOST, lineText };
    if (freeSlot >= 0) {
        uint64_t held = 0;
        if (!readQword(tableEntryAt(story, freeSlot), &held)
            || held == global_gamePointer[story][freeSlot])
            return;
        int carried = 0;
        AcquireSRWLockExclusive(&global_lendLock);
        AGAIN_TRY {
            const LendRecord* lend = lendAt(story, freeSlot);
            if (lend) {
                carried = lend->save;
                markRefusal(story, carried);
            }
        }
        AGAIN_EXCEPT {}
        ReleaseSRWLockExclusive(&global_lendLock);
        if (carried)
            addLine(&lines, "the game's first free number for a new save, Save Game %d of %s, "
                    "was carrying Save Game %d", freeSlot + 1, storyNameOf(story), carried);
        writeLines(&lines);
        return;
    }
    const int save = firstFreeExtra(story, list, 0);
    if (save < 0) {
        addLine(&lines, "no new save of %s was made, since Save Games 1 to 50 are all in use",
                storyNameOf(story));
        writeLines(&lines);
        return;
    }
    LendWhy why;
    const ULONGLONG started = GetTickCount64();
    ULONGLONG waited = 0;
    int slot = AGAIN_NO_SLOT, contextMade = 0, slept = 0;
    for (;;) {
        SlotFacts facts;
        gatherSlotFacts(story, save, &facts);
        memset(&why, 0, sizeof(why));
        AcquireSRWLockExclusive(&global_lendLock);
        AGAIN_TRY {
            int first = -1, relaxed = 0;
            if (lendTo(story, save))
                why.reason = AGAIN_WHY_TARGET_CARRIED;
            else if (usableSlots(story, save, AGAIN_FROM_FRAME, 0, AGAIN_NO_SLOT, &facts, &first,
                                 &relaxed, nullptr, &why))
                slot = lendSlot(story, save, first, AGAIN_PURPOSE_NEW_SAVE, key, AGAIN_FROM_FRAME,
                                facts.targetStaged, &lines, &why);
            if (slot >= 0) {
                beginLendChange();
                contextMade = addContext(AGAIN_CONTEXT_NEW_SAVE, AGAIN_FROM_FRAME, key, top,
                                         story, slot, save);
                endLendChange();
            }
        }
        AGAIN_EXCEPT { why.reason = AGAIN_WHY_MANAGER_UNREAD; }
        ReleaseSRWLockExclusive(&global_lendLock);
        const ULONGLONG spent = elapsedSince(GetTickCount64(), started);
        if (slot != AGAIN_NO_SLOT || spent >= AGAIN_LIST_WAIT_MOST || !syncClearsCause(&why)) {
            waited = slept ? spent : 0;
            break;
        }
        Sleep(AGAIN_LIST_WAIT_STEP);
        slept = 1;
    }
    if (slot == AGAIN_NO_SLOT) {
        char words[AGAIN_LINE_BYTES], wait[96];
        whyWords(&why, words, sizeof(words));
        waitWords(waited, wait, sizeof(wait));
        addLine(&lines, "Save Game %d of %s was not made as a new save, since %s%s", save,
                storyNameOf(story), words, wait);
    } else if (slot >= 0 && !contextMade)
        addLine(&lines, "Save Game %d of %s was not made as a new save, since the mod had no "
                "room left to follow it", save, storyNameOf(story));
    writeLines(&lines);
}

static void newSaveNamed(void* registers, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY { newSaveNaming(registers); }
    AGAIN_EXCEPT { faultLine(&global_newSaveFaulted, "work at the naming of a new save"); }
}


typedef char (*PartOneRowFiller)(void* row, const char* name, const void* record,
                                 const void* time, char autosavePass);
typedef char (*PartTwoRowFiller)(void* row, const char* name, const void* record,
                                 const void* time, char autosavePass, char prefix);

struct ListEntry {
    uint64_t name;
    uint64_t record;
    uint64_t time;
};

#define AGAIN_EVENT_BYTES               0x140
#define AGAIN_EVENT_PARAMETER_BYTES     0x10
#define AGAIN_EVENT_ROW_PARAMETER       2
#define AGAIN_PART_ONE_EVENT_COUNT      0x130
#define AGAIN_PART_ONE_EVENT_PARAMETERS 0x30
#define AGAIN_PART_TWO_EVENT_COUNT      0x128
#define AGAIN_PART_TWO_EVENT_PARAMETERS 0x28

static const char* const itemClickedName = "item-clicked";
static const char* const savePageName = "menu/page-saveload";
static const char* const updateEventName = "update";

static uint64_t      global_eventDefaultAt = 0;
static unsigned      global_eventCountAt = 0;
static unsigned      global_eventParametersAt = 0;
static uint64_t      global_itemClickedId = 0;
static uint64_t      global_savePageId = 0;
static uint64_t      global_ignoredEvent[AGAIN_EVENT_BYTES / 8];
static volatile LONG global_saveGuiNameSeen = 0;
static volatile LONG global_fillFaulted = 0;
static volatile LONG global_viewsLined = 0;
static volatile LONG global_buildLined = 0;
static volatile LONG global_pressFaulted = 0;

#define AGAIN_METHOD_COUNT 0x10
#define AGAIN_METHOD_FILE  0x20
#define AGAIN_METHOD_DATA  0x48

static uint8_t* viewAt(int set, int view) {
    return global_rowViews
         + ((size_t)set * AGAIN_VIEWS_PER_SET + (size_t)view) * global_saveLayout->objectBytes;
}

static void showObjectState(uint8_t* view, uint64_t object) {
    const SaveLayout* layout = global_saveLayout;
    const uint32_t from = layout->objectCount + 4;
    readMemory(object + from, view + from, layout->objectBytes - from);
}

static void listEntryOf(uint64_t list, int offered, unsigned index, ListEntry* out) {
    const SaveLayout* layout = global_saveLayout;
    out->name = list + (offered ? layout->listSelectableNames : layout->listNames)
              + (uint64_t)index * AGAIN_LIST_NAME_BYTES;
    out->record = list + (offered ? layout->listSelectableRecords : layout->listRecords)
                + (uint64_t)index * AGAIN_LIST_RECORD_BYTES;
    out->time = list + (offered ? layout->listSelectableTimes : layout->listTimes)
              + (uint64_t)index * AGAIN_LIST_TIME_BYTES;
}

static unsigned listCountOf(uint64_t list, int offered) {
    const SaveLayout* layout = global_saveLayout;
    unsigned count = 0;
    if (!readDword(list + (offered ? layout->listSelectableCount : layout->listCount), &count))
        return 0;
    return count > layout->listMost ? layout->listMost : count;
}

static int numbersOffered(uint64_t list, int story) {
    ListFacts offered;
    if (!readListFacts(list, 1, story, 0, &offered)) return -1;
    int count = 0;
    for (int j = 0; j < AGAIN_NUMBERED; ++j)
        if (offered.index[j] >= 0) ++count;
    return count;
}

static int methodsAsKnown(uint64_t object) {
    uint64_t table = 0, count = 0, file = 0, data = 0;
    return readQword(object, &table) && readQword(table + AGAIN_METHOD_COUNT, &count)
        && readQword(table + AGAIN_METHOD_FILE, &file)
        && readQword(table + AGAIN_METHOD_DATA, &data) && count == global_rowCountEntry
        && file == global_rowFileEntry && data == global_rowDataEntry;
}

static int pageStoryOf(uint64_t object) {
    const SaveLayout* layout = global_saveLayout;
    unsigned char debugFolders = 1, prefix = 1;
    unsigned value = 0;
    if (!global_savesOn || global_savesEnding || global_savesEnded || global_rowsOff
        || !readByte(global_debugFoldersAt, &debugFolders) || debugFolders
        || !readDword(global_saveStoryNowAt, &value))
        return AGAIN_NOT_HANDLED;
    if (layout->objectPrefix && (!readByte(object + layout->objectPrefix, &prefix) || prefix))
        return AGAIN_NOT_HANDLED;
    return storyIndexOf((int)value);
}

static void writePageMode(uint64_t object, uint64_t list, int story) {
    const uint64_t at = object + global_saveLayout->objectMode;
    unsigned mode = AGAIN_PAGE_MODE_LOAD;
    if (!readDword(at, &mode) || mode == AGAIN_PAGE_MODE_LOAD
        || numbersOffered(list, story) != AGAIN_NUMBERED)
        return;
    const int save = firstFreeExtra(story, list, 0);
    writeDword(at, save >= 0 && lastingBlock() == AGAIN_WHY_FOUND ? AGAIN_PAGE_MODE_NEW_SAVE
                                                                 : AGAIN_PAGE_MODE_FULL);
}

static void fillStarting(void* registers) {
    const SaveLayout* layout = global_saveLayout;
    const uint64_t object = loaderHookRegister(registers, LOADER_REGISTER_RCX);
    const uint64_t list = loaderHookRegister(registers, LOADER_REGISTER_RDX)
                        - layout->listSelectableNames;
    const int completedOnly = newGamePlusListStory() != AGAIN_NOT_HANDLED;
    const int anySave = completedOnly && newGamePlusListAnySave();
    AcquireSRWLockExclusive(&global_rowsLock);
    global_rowsObject = object;
    global_rowsList = list;
    InterlockedExchange(&global_rowsCompletedOnly, completedOnly);
    InterlockedExchange(&global_rowsAnySave, anySave);
    InterlockedExchange(&global_rowsHandled, 0);
    InterlockedExchange(&global_rowsOwed, 0);
    InterlockedExchange(&global_rowsActive, 0);
    InterlockedExchange(&global_rowsFaulted, 0);
    ReleaseSRWLockExclusive(&global_rowsLock);
    char leaveOut[AGAIN_NAME_BYTES];
    leaveOut[0] = 0;
    AcquireSRWLockExclusive(&global_lendLock);
    AGAIN_TRY {
        pageShownLocked();
        global_pageDirectory = list;
        if (global_leaveOutDirectory == list) memcpy(leaveOut, global_leaveOut, sizeof(leaveOut));
    }
    AGAIN_EXCEPT {}
    ReleaseSRWLockExclusive(&global_lendLock);
    if (!InterlockedExchange(&global_rowsChecked, 1) && !methodsAsKnown(object)) {
        InterlockedExchange(&global_rowsOff, 1);
        writeLog("saves 21 to 50 are not shown on the save page this session, since the "
                 "save list's functions are not the ones the mod knows; the game's own "
                 "rows are shown");
    }
    const int story = pageStoryOf(object);
    if (story == AGAIN_NOT_HANDLED) return;
    writePageMode(object, list, story);
    AcquireSRWLockExclusive(&global_rowsLock);
    if (global_rowsObject == object && global_rowsList == list) {
        global_rowsStory = story;
        memcpy(global_rowsLeaveOut, leaveOut, sizeof(leaveOut));
        InterlockedExchange(&global_rowsHandled, 1);
        InterlockedExchange(&global_rowsOwed, 1);
    }
    ReleaseSRWLockExclusive(&global_rowsLock);
}

static void rowsFilling(void* registers, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY { fillStarting(registers); }
    AGAIN_EXCEPT { faultLine(&global_fillFaulted, "work at the save list's fill"); }
}

static int fillRow(uint8_t* row, const ListEntry* entry, int autosavePass) {
    const char* name = (const char*)(uintptr_t)entry->name;
    const void* record = (const void*)(uintptr_t)entry->record;
    const void* time = (const void*)(uintptr_t)entry->time;
    const char pass = autosavePass ? 1 : 0;
    if (global_game == AGAIN_GAME_PART_TWO)
        return ((PartTwoRowFiller)(uintptr_t)global_rowFiller)(row, name, record, time, pass, 0)
            != 0;
    return ((PartOneRowFiller)(uintptr_t)global_rowFiller)(row, name, record, time, pass) != 0;
}

static void describeRow(RowSet* rows, int kind, int number, const char* name) {
    RowDescriptor* one = &rows->row[rows->count++];
    one->kind = kind;
    one->number = number;
    formatInto(one->name, sizeof(one->name), "%s", name);
}

static void addSaveRow(int set, RowSet* rows, int kind, int number, const char* name,
                       const ListEntry* entry, int autosavePass, int* skipped) {
    uint8_t* row = viewAt(set, rows->count) + AGAIN_OBJECT_ROWS;
    memset(row, 0, AGAIN_ROW_BYTES);
    if (fillRow(row, entry, autosavePass)) describeRow(rows, kind, number, name);
    else ++*skipped;
}

static void finishView(uint8_t* view, const uint8_t* header, uint64_t object, int count) {
    const int32_t rows = count;
    memcpy(view, header, AGAIN_OBJECT_ROWS);
    memcpy(view + global_saveLayout->objectCount, &rows, sizeof(rows));
    showObjectState(view, object);
}

static int buildRowsLocked(uint64_t object, int* skipped) {
    const SaveLayout* layout = global_saveLayout;
    const uint64_t list = global_rowsList;
    const int story = global_rowsStory;
    const int completedOnly = global_rowsCompletedOnly != 0;
    const int anySave = global_rowsAnySave != 0;
    const int set = global_rowViewSetShown ? 0 : 1;
    RowSet* rows = &global_rowSet[set];
    uint8_t header[AGAIN_OBJECT_ROWS];
    unsigned mode = 0, gameCount = 0;
    ListFacts offered;
    *skipped = 0;
    rows->count = 0;
    if (!readMemory(object, header, sizeof(header))
        || !readDword(object + layout->objectMode, &mode)
        || !readDword(object + layout->objectCount, &gameCount)
        || !readListFacts(list, 1, story, 0, &offered))
        return 0;
    const unsigned offeredCount = listCountOf(list, 1);
    for (unsigned i = 0; i < offeredCount; ++i) {
        ListEntry entry;
        char name[AGAIN_NAME_BYTES];
        int number = 0;
        listEntryOf(list, 1, i, &entry);
        if (!readName(entry.name, name)
            || classifyName(name, story, &number) != AGAIN_NAME_AUTOSAVE)
            continue;
        if (!completedOnly || completedKnown(name, suffixOfFolder(name, story), anySave))
            addSaveRow(set, rows, AGAIN_ROW_KIND_AUTOSAVE, number, name, &entry, 1, skipped);
        break;
    }
    if (mode == AGAIN_PAGE_MODE_NEW_SAVE && !completedOnly)
        for (unsigned j = 0; j < gameCount && j < AGAIN_GAME_ROWS; ++j) {
            const uint64_t at = object + AGAIN_OBJECT_ROWS + (uint64_t)j * AGAIN_ROW_BYTES;
            unsigned char hasSave = 1, separator = 1;
            if (!readByte(at + AGAIN_ROW_HAS_SAVE, &hasSave)
                || !readByte(at + AGAIN_ROW_SEPARATOR, &separator) || hasSave || separator)
                continue;
            if (!readMemory(at, viewAt(set, rows->count) + AGAIN_OBJECT_ROWS, AGAIN_ROW_BYTES))
                return 0;
            describeRow(rows, AGAIN_ROW_KIND_NEW_SAVE, -1, "");
            break;
        }
    if (rows->count) {
        uint8_t* row = viewAt(set, rows->count) + AGAIN_OBJECT_ROWS;
        memset(row, 0, AGAIN_ROW_BYTES);
        row[AGAIN_ROW_SEPARATOR] = 1;
        describeRow(rows, AGAIN_ROW_KIND_SEPARATOR, -1, "");
    }
    const unsigned fullCount = listCountOf(list, 0);
    for (unsigned i = 0; i < fullCount && rows->count < AGAIN_ROWS_MOST; ++i) {
        ListEntry entry;
        char name[AGAIN_NAME_BYTES];
        int number = 0;
        listEntryOf(list, 0, i, &entry);
        if (!readName(entry.name, name)) continue;
        const int kind = classifyName(name, story, &number);
        const int listed = (kind == AGAIN_NAME_NUMBERED && offered.index[number] >= 0)
                        || (kind == AGAIN_NAME_EXTRA && strcmp(name, global_rowsLeaveOut) != 0);
        if (!listed
            || (completedOnly && !completedKnown(name, suffixOfFolder(name, story), anySave)))
            continue;
        addSaveRow(set, rows,
                   kind == AGAIN_NAME_NUMBERED ? AGAIN_ROW_KIND_NUMBERED : AGAIN_ROW_KIND_EXTRA,
                   number, name, &entry, 0, skipped);
    }
    for (int r = 0; r < rows->count; ++r) finishView(viewAt(set, r), header, object, 1);
    finishView(viewAt(set, AGAIN_COUNT_VIEW), header, object, rows->count);
    uint8_t* empty = viewAt(set, AGAIN_EMPTY_VIEW);
    memset(empty + AGAIN_OBJECT_ROWS, 0, AGAIN_ROW_BYTES);
    finishView(empty, header, object, 0);
    InterlockedExchange(&global_rowViewSetShown, set);
    return 1;
}

static void buildOwedRows(uint64_t object) {
    char lineText[AGAIN_LINES_MOST][AGAIN_LINE_BYTES];
    LineList lines = { 0, AGAIN_LINES_MOST, lineText };
    AcquireSRWLockExclusive(&global_rowsLock);
    if (global_rowsOwed && object == global_rowsObject) {
        InterlockedExchange(&global_rowsOwed, 0);
        int built = 0, skipped = 0;
        AGAIN_TRY { built = buildRowsLocked(object, &skipped); }
        AGAIN_EXCEPT { built = 0; }
        InterlockedExchange(&global_rowsActive, built ? 1 : 0);
        if (!built && !InterlockedExchange(&global_buildLined, 1))
            addLine(&lines, "the mod's save list could not be built, so the save page shows "
                    "the game's own rows until it is next opened");
        else if (built && skipped == 1)
            addLine(&lines, "one save of %s could not be shown in the save list",
                    storyNameOf(global_rowsStory));
        else if (built && skipped)
            addLine(&lines, "%d saves of %s could not be shown in the save list", skipped,
                    storyNameOf(global_rowsStory));
    }
    ReleaseSRWLockExclusive(&global_rowsLock);
    writeLines(&lines);
}

static void viewsFaulted(void* registers, int countAsked) {
    InterlockedExchange(&global_rowsFaulted, 1);
    AGAIN_TRY {
        uint8_t* empty = viewAt(global_rowViewSetShown ? 1 : 0, AGAIN_EMPTY_VIEW);
        loaderHookSetRegister(registers, LOADER_REGISTER_RCX, (uint64_t)(uintptr_t)empty);
        if (!countAsked) loaderHookSetRegister(registers, LOADER_REGISTER_RDX, 0);
    }
    AGAIN_EXCEPT {}
    if (!InterlockedExchange(&global_viewsLined, 1))
        writeLog("the mod's save list faulted; the save page shows the game's own rows and "
                 "takes no choice until it is next opened");
}

static void giveView(void* registers, int countAsked) {
    const uint64_t object = loaderHookRegister(registers, LOADER_REGISTER_RCX);
    if (!object || object != global_rowsObject) return;
    if (global_rowsOwed) buildOwedRows(object);
    int faulted = 0;
    AcquireSRWLockShared(&global_rowsLock);
    AGAIN_TRY {
        if (object == global_rowsObject && global_rowsActive && !global_rowsFaulted) {
            const int set = global_rowViewSetShown ? 1 : 0;
            const int row = (int)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RDX);
            const int view = countAsked ? AGAIN_COUNT_VIEW
                           : (row >= 0 && row < global_rowSet[set].count) ? row
                           : AGAIN_EMPTY_VIEW;
            uint8_t* at = viewAt(set, view);
            showObjectState(at, object);
            loaderHookSetRegister(registers, LOADER_REGISTER_RCX, (uint64_t)(uintptr_t)at);
            if (!countAsked) loaderHookSetRegister(registers, LOADER_REGISTER_RDX, 0);
        }
    }
    AGAIN_EXCEPT { faulted = 1; }
    ReleaseSRWLockShared(&global_rowsLock);
    if (faulted) viewsFaulted(registers, countAsked);
}

static void saveGuiNameFound(void* registers) {
    const uint64_t name = loaderHookRegister(registers, LOADER_REGISTER_R8);
    if (global_saveGuiNameSeen || !inData(name)
        || InterlockedExchange(&global_saveGuiNameSeen, 1))
        return;
    AcquireSRWLockExclusive(&global_lendLock);
    global_saveGuiNameAt = name;
    ReleaseSRWLockExclusive(&global_lendLock);
}

static void rowCountAsked(void* registers, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY { giveView(registers, 1); }
    AGAIN_EXCEPT { viewsFaulted(registers, 1); }
}

static void rowFileAsked(void* registers, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY { giveView(registers, 0); }
    AGAIN_EXCEPT { viewsFaulted(registers, 0); }
}

static void rowDataAsked(void* registers, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY { giveView(registers, 0); }
    AGAIN_EXCEPT { viewsFaulted(registers, 0); }
}

static void rowNameAsked(void* registers, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY {
        saveGuiNameFound(registers);
        giveView(registers, 0);
    }
    AGAIN_EXCEPT { viewsFaulted(registers, 0); }
}

static void rowDeleteAsked(void* registers, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY { giveView(registers, 0); }
    AGAIN_EXCEPT { viewsFaulted(registers, 0); }
}

static void rowDetailsAsked(void* registers, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY { giveView(registers, 0); }
    AGAIN_EXCEPT { viewsFaulted(registers, 0); }
}

static int gameRowOf(uint64_t object, unsigned row, int story, RowDescriptor* out) {
    unsigned count = 0;
    if (!readDword(object + global_saveLayout->objectCount, &count) || row >= count
        || row >= AGAIN_GAME_ROWS)
        return 0;
    const uint64_t at = object + AGAIN_OBJECT_ROWS + (uint64_t)row * AGAIN_ROW_BYTES;
    unsigned char hasSave = 0, separator = 0;
    if (!readByte(at + AGAIN_ROW_HAS_SAVE, &hasSave)
        || !readByte(at + AGAIN_ROW_SEPARATOR, &separator))
        return 0;
    memset(out, 0, sizeof(*out));
    out->number = -1;
    if (separator) {
        out->kind = AGAIN_ROW_KIND_SEPARATOR;
    } else if (!hasSave) {
        out->kind = AGAIN_ROW_KIND_NEW_SAVE;
    } else if (readName(at, out->name)) {
        int number = 0;
        const int kind = classifyName(out->name, story, &number);
        out->number = number;
        out->kind = kind == AGAIN_NAME_NUMBERED ? AGAIN_ROW_KIND_NUMBERED
                  : kind == AGAIN_NAME_EXTRA    ? AGAIN_ROW_KIND_EXTRA
                  : kind == AGAIN_NAME_AUTOSAVE ? AGAIN_ROW_KIND_AUTOSAVE : AGAIN_ROW_KIND_NONE;
    }
    return 1;
}

static int carriedSaveOf(int story, uint64_t held) {
    for (int i = 0; i < AGAIN_EXTRAS; ++i)
        if (held == modPointerOf(story, AGAIN_FIRST_EXTRA + i)) return AGAIN_FIRST_EXTRA + i;
    return -1;
}

static int newGamePlusRow(const RowDescriptor* row, int story, int anySave) {
    return (row->kind == AGAIN_ROW_KIND_AUTOSAVE || row->kind == AGAIN_ROW_KIND_NUMBERED
            || row->kind == AGAIN_ROW_KIND_EXTRA)
        && completedKnown(row->name, suffixOfFolder(row->name, story), anySave);
}

static int reservationGivenBack(int story, int slot, int carried, int* purpose) {
    char lineText[AGAIN_LINES_MOST][AGAIN_LINE_BYTES];
    LineList lines = { 0, AGAIN_LINES_MOST, lineText };
    int given = AGAIN_NOT_HANDLED;
    AcquireSRWLockExclusive(&global_lendLock);
    AGAIN_TRY {
        LendRecord* lend = lendAt(story, slot);
        SaveSnapshot snapshot;
        if (lend && lend->save == carried) {
            *purpose = lend->purpose;
            given = 0;
            if (readSaveSnapshot(&snapshot)
                && (reservationMovable(lend, &snapshot) || lendDone(lend, &snapshot))) {
                beginLendChange();
                giveBackLocked(lend, snapshot.worker, &lines);
                endLendChange();
                given = 1;
            }
        }
    }
    AGAIN_EXCEPT {}
    ReleaseSRWLockExclusive(&global_lendLock);
    writeLines(&lines);
    return given;
}

static int pressRefused(unsigned row, char* why, size_t room, RowDescriptor* pressed) {
    RowDescriptor chosen;
    memset(&chosen, 0, sizeof(chosen));
    memset(pressed, 0, sizeof(*pressed));
    const int listStory = newGamePlusListStory();
    const int listAnySave = newGamePlusListAnySave();
    AcquireSRWLockShared(&global_rowsLock);
    const int handled = global_rowsHandled != 0;
    const int faulted = global_rowsFaulted != 0;
    const int active = global_rowsActive != 0;
    const uint64_t object = global_rowsObject;
    const uint64_t list = global_rowsList;
    const int story = global_rowsStory;
    int found = 0;
    if (active) {
        const RowSet* rows = &global_rowSet[global_rowViewSetShown ? 1 : 0];
        if (row < (unsigned)rows->count) {
            chosen = rows->row[row];
            found = 1;
        }
    }
    ReleaseSRWLockShared(&global_rowsLock);
    if (!handled) {
        if (listStory == AGAIN_NOT_HANDLED) return 0;
        formatInto(why, room, "the choice in the save list for New Game Plus was not taken, since "
                   "the list was the game's own and not the mod's");
        return 1;
    }
    if (faulted) {
        formatInto(why, room, "the choice on the save page was not taken, since the mod's "
                   "save list had faulted; it works again when the save page is next opened");
        return 1;
    }
    if (!active) found = gameRowOf(object, row, story, &chosen);
    if (!found) {
        if (!active && listStory == AGAIN_NOT_HANDLED) return 0;
        formatInto(why, room, "the choice on the save page was not taken, since the row "
                   "chosen is no longer in the save list");
        return 1;
    }
    if (listStory != AGAIN_NOT_HANDLED
        && (listStory != story || !newGamePlusRow(&chosen, story, listAnySave))) {
        formatInto(why, room, "the choice in the save list for New Game Plus was not taken, since "
                   "the mod could not read the row chosen as a %s of %s",
                   listAnySave ? "save" : "completed save", storyNameOf(listStory));
        return 1;
    }
    *pressed = chosen;
    unsigned mode = AGAIN_PAGE_MODE_LOAD;
    if (!readDword(object + global_saveLayout->objectMode, &mode)) return 0;
    const int lasting = lastingBlock();
    if (chosen.kind == AGAIN_ROW_KIND_EXTRA) {
        if (lasting == AGAIN_WHY_FOUND) return 0;
        formatInto(why, room, "Save Game %d of %s was not %s, since %s", chosen.number,
                   storyNameOf(story), mode == AGAIN_PAGE_MODE_LOAD ? "loaded" : "saved",
                   lendWhyWords[lasting]);
        return 1;
    }
    if (chosen.kind == AGAIN_ROW_KIND_NEW_SAVE) {
        if (numbersOffered(list, story) != AGAIN_NUMBERED) return 0;
        const int save = firstFreeExtra(story, list, 0);
        if (save >= 0 && lasting == AGAIN_WHY_FOUND) return 0;
        formatInto(why, room, "no new save of %s was made, since %s", storyNameOf(story),
                   lendWhyWords[save < 0 ? AGAIN_WHY_ALL_USED : lasting]);
        return 1;
    }
    if (chosen.kind == AGAIN_ROW_KIND_NUMBERED) {
        uint64_t held = 0;
        if (!readQword(tableEntryAt(story, chosen.number), &held)
            || held == global_gamePointer[story][chosen.number])
            return 0;
        const int carried = carriedSaveOf(story, held);
        int purpose = 0;
        const int given = carried > 0
                        ? reservationGivenBack(story, chosen.number, carried, &purpose)
                        : AGAIN_NOT_HANDLED;
        if (given > 0 || (given == 0 && mode == AGAIN_PAGE_MODE_LOAD && deferredLoadPossible()))
            return 0;
        if (given == 0) {
            formatInto(why, room, "Save Game %d of %s was not %s, since its number was carrying "
                       "Save Game %d, %s", chosen.number + 1, storyNameOf(story),
                       mode == AGAIN_PAGE_MODE_LOAD ? "loaded" : "saved", carried,
                       carriedWorkOf(purpose));
            return 1;
        }
        formatInto(why, room, "Save Game %d of %s was not chosen, since the game's table "
                   "of save folders did not name its folder at that moment",
                   chosen.number + 1, storyNameOf(story));
        return 1;
    }
    return 0;
}

static void pressArriving(void* registers) {
    const uint64_t event = loaderHookRegister(registers, LOADER_REGISTER_RDX);
    uint64_t id = 0, page = 0;
    uint16_t word = 0;
    if (!readQword(event, &id) || id != global_itemClickedId
        || !readMemory(event + global_eventCountAt, &word, sizeof(word)))
        return;
    const int parameters = (int16_t)word;
    const uint64_t first = parameters > 0 ? event + global_eventParametersAt
                                          : global_eventDefaultAt;
    const uint64_t rowAt = parameters > AGAIN_EVENT_ROW_PARAMETER
        ? event + global_eventParametersAt
              + AGAIN_EVENT_ROW_PARAMETER * AGAIN_EVENT_PARAMETER_BYTES
        : global_eventDefaultAt;
    unsigned row = 0;
    if (!readQword(first, &page) || page != global_savePageId || !readDword(rowAt, &row))
        return;
    char why[AGAIN_LINE_BYTES];
    why[0] = 0;
    RowDescriptor pressed;
    if (pressRefused(row, why, sizeof(why), &pressed)) {
        loaderHookSetRegister(registers, LOADER_REGISTER_RDX,
                              (uint64_t)(uintptr_t)global_ignoredEvent);
        writeLog("%s", why);
        return;
    }
    const ULONGLONG now = GetTickCount64();
    InterlockedExchange64(&global_pressAcceptedTime, (LONG64)now);
    if (!pressed.name[0]) return;
    AcquireSRWLockExclusive(&global_lendLock);
    memcpy(global_pressName, pressed.name, AGAIN_NAME_BYTES);
    global_pressNameTime = now;
    ReleaseSRWLockExclusive(&global_lendLock);
}

static void pageEventArrived(void* registers, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY { pressArriving(registers); }
    AGAIN_EXCEPT { faultLine(&global_pressFaulted, "check of a choice on the save page"); }
}

static void startEntering(void* registers) {
    const uint64_t key = currentKey();
    const uint64_t rsp = gameStackOf(registers);
    const int mode = (int)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RDX);
    const int slot = (int)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_R9);
    unsigned value = 0;
    const int story = readDword(loaderHookRegister(registers, LOADER_REGISTER_R8), &value)
                    ? storyIndexOf((int)value) : AGAIN_NOT_HANDLED;
    uint64_t worker = 0;
    readQword(global_saveManager + global_saveLayout->managerWorker, &worker);
    AcquireSRWLockExclusive(&global_lendLock);
    beginLendChange();
    AGAIN_TRY {
        for (int i = 0; i < AGAIN_STARTS_MOST; ++i) {
            StartInFlight* start = &global_startInFlight[i];
            if (start->present) continue;
            start->present = 1;
            start->key = key;
            start->entryRsp = rsp;
            start->mode = mode;
            start->story = story;
            start->slot = slot;
            start->time = GetTickCount64();
            break;
        }
        if (saveOrLoad(mode) && story != AGAIN_NOT_HANDLED && lendAt(story, slot)) {
            for (int c = 0; c < AGAIN_CONTEXTS_MOST; ++c) {
                LendContext* one = &global_lendState.context[c];
                if (!one->present || one->key != key || rsp >= one->stackTop
                    || rsp + AGAIN_CONTEXT_WINDOW < one->stackTop)
                    continue;
                LendRecord* lend = lendTo(one->story, one->save);
                if (lend) restoreCountLocked(lend, worker);
                memset(one, 0, sizeof(*one));
            }
        }
    }
    AGAIN_EXCEPT {}
    endLendChange();
    ReleaseSRWLockExclusive(&global_lendLock);
}

static void saveStarted(void* registers, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY { startEntering(registers); }
    AGAIN_EXCEPT { faultLine(&global_startFaulted, "work at SaveManager::Start"); }
    newGamePlusStartSeen(registers);
}

#define AGAIN_PART_ONE_START_FRAME 0x148
#define AGAIN_PART_TWO_START_FRAME 0x168

static void startReturning(void* registers) {
    const uint64_t key = currentKey();
    const uint64_t entry = gameStackOf(registers)
                         + (global_game == AGAIN_GAME_PART_TWO ? AGAIN_PART_TWO_START_FRAME
                                                               : AGAIN_PART_ONE_START_FRAME);
    AcquireSRWLockExclusive(&global_lendLock);
    beginLendChange();
    AGAIN_TRY {
        for (int i = 0; i < AGAIN_STARTS_MOST; ++i) {
            StartInFlight* start = &global_startInFlight[i];
            if (!start->present || start->key != key || start->entryRsp != entry) continue;
            LendRecord* lend = saveOrLoad(start->mode) && start->story != AGAIN_NOT_HANDLED
                             ? lendAt(start->story, start->slot) : nullptr;
            if (lend && lend->claim.open && lend->claim.key == key) lend->claim.open = 0;
            memset(start, 0, sizeof(*start));
            break;
        }
    }
    AGAIN_EXCEPT {}
    endLendChange();
    ReleaseSRWLockExclusive(&global_lendLock);
}

static void saveStartReturned(void* registers, void*) {
    if (!global_savesPlaced) return;
    AGAIN_TRY { startReturning(registers); }
    AGAIN_EXCEPT { faultLine(&global_startFaulted, "work at SaveManager::Start"); }
}


#define AGAIN_RECORD_BYTES         0x40
#define AGAIN_RECORD_READER        0xB8
#define AGAIN_RECORD_MARK          0x00
#define AGAIN_RECORD_OWN_SLOT      0x04
#define AGAIN_RECORD_MODE          0x08
#define AGAIN_RECORD_SPEEDRUN      0x14
#define AGAIN_RECORD_UNSET         0xFFu
#define AGAIN_PART_TWO_RECORD_FLAG 0x22
#define AGAIN_PART_TWO_RECORD_LAST 0x24

typedef void (*RecordReader)(uint64_t object, void* record);

struct PlaythroughRecord {
    unsigned char mark;
    int           ownSlot;
    int           active;
};

static volatile LONG global_recordLined = 0;
static volatile LONG global_backupFaulted = 0;
static volatile LONG global_countFaulted = 0;
static volatile LONG global_reserveLined = 0;

static int readPlaythroughRecord(PlaythroughRecord* out) {
    uint8_t record[AGAIN_RECORD_BYTES];
    uint64_t object = 0, table = 0, reader = 0;
    int ok = readQword(global_recordHolderAt, &object) && object && readQword(object, &table)
          && readQword(table + AGAIN_RECORD_READER, &reader) && inCode(reader);
    if (ok && global_game == AGAIN_GAME_PART_ONE) {
        uint64_t state = 0, second = 0;
        ok = reader == global_recordVirtual && readQword(global_recordReadAt[0], &state)
          && state && readQword(global_recordReadAt[1], &second) && second;
    }
    if (ok) {
        const int32_t none = -1;
        memset(record, 0, sizeof(record));
        memcpy(record + AGAIN_RECORD_OWN_SLOT, &none, sizeof(none));
        memcpy(record + AGAIN_RECORD_MODE, &none, sizeof(none));
        record[AGAIN_RECORD_SPEEDRUN] = AGAIN_RECORD_UNSET;
        if (global_game == AGAIN_GAME_PART_TWO) {
            record[AGAIN_PART_TWO_RECORD_FLAG] = 1;
            memcpy(record + AGAIN_PART_TWO_RECORD_LAST, &none, sizeof(none));
        }
        AGAIN_TRY { ((RecordReader)(uintptr_t)reader)(object, record); }
        AGAIN_EXCEPT { ok = 0; }
        ok = ok && record[AGAIN_RECORD_SPEEDRUN] != AGAIN_RECORD_UNSET;
    }
    if (!ok) {
        if (!InterlockedExchange(&global_recordLined, 1))
            writeLog("an automatic backup was left to the game (saves 1 to 20), since the "
                     "game's record of the playthrough could not be read");
        return 0;
    }
    int32_t own = 0, mode = 0;
    memcpy(&own, record + AGAIN_RECORD_OWN_SLOT, sizeof(own));
    memcpy(&mode, record + AGAIN_RECORD_MODE, sizeof(mode));
    out->mark = record[AGAIN_RECORD_MARK];
    out->ownSlot = own >= 0 && own < AGAIN_NUMBERED ? own : AGAIN_NO_SLOT;
    out->active = out->mark && (mode != 0 || record[AGAIN_RECORD_SPEEDRUN] == 1);
    return 1;
}

#define AGAIN_PART_ONE_STORIES_TRIED 2
#define AGAIN_PART_TWO_STORIES_TRIED 3

#define AGAIN_ACTIVE_NONE     0
#define AGAIN_ACTIVE_NUMBERED 1

static int activeSaveOf(uint64_t list, unsigned char mark, int story) {
    const SaveLayout* layout = global_saveLayout;
    const int tried = global_game == AGAIN_GAME_PART_TWO ? AGAIN_PART_TWO_STORIES_TRIED
                                                         : AGAIN_PART_ONE_STORIES_TRIED;
    const unsigned count = list ? listCountOf(list, 0) : 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned char held = 0;
        char name[AGAIN_LIST_NAME_BYTES];
        if (!readByte(list + layout->listMarks + i, &held) || held != mark
            || !readMemory(list + layout->listNames + (uint64_t)i * AGAIN_LIST_NAME_BYTES, name,
                           sizeof(name)))
            continue;
        name[sizeof(name) - 1] = 0;
        for (int value = 0; value < tried; ++value) {
            const int s = storyIndexOf(value);
            int number = 0;
            if (s == AGAIN_NOT_HANDLED) continue;
            const int kind = classifyName(name, s, &number);
            uint64_t entry = 0;
            if (kind == AGAIN_NAME_NUMBERED && readQword(tableEntryAt(s, number), &entry)
                && entry == global_gamePointer[s][number])
                return AGAIN_ACTIVE_NUMBERED;
            if (kind == AGAIN_NAME_EXTRA && s == story) return number;
        }
    }
    return AGAIN_ACTIVE_NONE;
}

static int numbersUsed(uint64_t list, int story) {
    ListFacts facts;
    if (!readListFacts(list, 0, story, 0, &facts)) return -1;
    int used = 0;
    for (int j = 0; j < AGAIN_NUMBERED; ++j)
        if (facts.exists[j] && !facts.failed[j]) ++used;
    return used;
}

struct BackupTarget {
    int       story;
    int       save;
    int       active;
    int       ownSlot;
    int       used;
    SlotFacts facts;
};

#define AGAIN_TARGET_GAME  0
#define AGAIN_TARGET_FOUND 1
#define AGAIN_TARGET_FULL  2

static int backupTargetOf(int story, const PlaythroughRecord* record, uint64_t list,
                          BackupTarget* out) {
    memset(out, 0, sizeof(*out));
    out->story = story;
    out->ownSlot = record->ownSlot;
    out->used = numbersUsed(list, story);
    if (record->active) {
        const int found = activeSaveOf(list, record->mark, story);
        if (found == AGAIN_ACTIVE_NUMBERED) return AGAIN_TARGET_GAME;
        if (found >= AGAIN_FIRST_EXTRA) {
            out->save = found;
            out->active = 1;
        }
    }
    if (!out->save) {
        if (out->used < AGAIN_NUMBERED) return AGAIN_TARGET_GAME;
        const int freeSave = firstFreeExtra(story, list, 1);
        if (freeSave < 0) return AGAIN_TARGET_FULL;
        out->save = freeSave;
    }
    gatherSlotFacts(story, out->save, &out->facts);
    return AGAIN_TARGET_FOUND;
}

static int backupsAllowed(void) {
    unsigned char debugFolders = 1;
    return global_savesOn && global_backupsOn && !global_savesEnding && !global_savesEnded
        && global_pathsKnown && readByte(global_debugFoldersAt, &debugFolders) && !debugFolders;
}

static void endDecisionContextsLocked(uint64_t key) {
    for (int c = 0; c < AGAIN_CONTEXTS_MOST; ++c) {
        LendContext* one = &global_lendState.context[c];
        if (one->present && one->kind == AGAIN_CONTEXT_DECISION && one->key == key)
            memset(one, 0, sizeof(*one));
    }
}

static void closeReservationsLocked(int story, int save) {
    for (int l = 0; l < AGAIN_LENDS_MOST; ++l) {
        LendRecord* lend = &global_lendState.lend[l];
        if (lend->present && lend->purpose == AGAIN_PURPOSE_RESERVATION && lend->story == story
            && lend->save != save)
            lend->claim.open = 0;
    }
}

static int backupLendLocked(const BackupTarget* target, int purpose, uint64_t key, int from,
                            LineList* lines, LendWhy* why) {
    memset(why, 0, sizeof(*why));
    LendRecord* lend = lendTo(target->story, target->save);
    if (lend && lend->purpose == AGAIN_PURPOSE_RESERVATION) {
        TakenNames taken;
        SaveSnapshot snapshot;
        char name[AGAIN_NAME_BYTES];
        readTakenNamesLocked(&taken);
        slotNameOf(lend->story, lend->slot, name);
        if (nameTaken(&taken, name) && readSaveSnapshot(&snapshot)
            && reservationMovable(lend, &snapshot)) {
            beginLendChange();
            giveBackLocked(lend, snapshot.worker, lines);
            endLendChange();
            lend = nullptr;
        }
    }
    if (lend) {
        const int reserved = lend->purpose == AGAIN_PURPOSE_RESERVATION;
        if (!target->active && !reserved) {
            why->reason = AGAIN_WHY_TARGET_CARRIED;
            return AGAIN_NO_SLOT;
        }
        if (reserved || !lend->claim.open) {
            beginLendChange();
            takeClaim(lend, key, from);
            if (reserved) lend->purpose = purpose;
            endLendChange();
        }
        return lend->slot;
    }
    int first = -1, relaxed = 0;
    if (!usableSlots(target->story, target->save, from, 0, target->ownSlot, &target->facts,
                     &first, &relaxed, nullptr, why))
        return AGAIN_NO_SLOT;
    return lendSlot(target->story, target->save, first, purpose, key, from,
                    target->facts.targetStaged, lines, why);
}

static void adjustCountLocked(LendRecord* lend, uint64_t worker) {
    const uint64_t list = workerListOf(worker);
    if (lend->count.at || !list) return;
    const uint64_t at = list + global_saveLayout->listExists
                      + (uint64_t)lend->story * AGAIN_LIST_STORY_BYTES + (uint64_t)lend->slot;
    unsigned char held = 0;
    if (!readByte(at, &held) || !held || !writeByte(at, 0)) return;
    lend->count.at = at;
    lend->count.held = held;
}

static int backupStoryOf(int value) {
    const int story = storyIndexOf(value);
    return story == value ? story : AGAIN_NOT_HANDLED;
}

static void decidingBackup(void* registers, int atOnce) {
    if (!backupsAllowed()) return;
    unsigned value = 0;
    uint64_t worker = 0;
    if (!readDword(global_saveStoryNowAt, &value)
        || !readQword(global_saveManager + global_saveLayout->managerWorker, &worker) || !worker)
        return;
    const int story = backupStoryOf((int)value);
    if (story == AGAIN_NOT_HANDLED) return;
    const int from = atOnce ? AGAIN_FROM_FRAME : AGAIN_FROM_TICK;
    const uint64_t key = currentKey();
    const uint64_t top = gameStackOf(registers);
    PlaythroughRecord record;
    BackupTarget target;
    memset(&target, 0, sizeof(target));
    const int found = readPlaythroughRecord(&record)
                    ? backupTargetOf(story, &record, workerListOf(worker), &target)
                    : AGAIN_TARGET_GAME;
    char lineText[AGAIN_LINES_MOST][AGAIN_LINE_BYTES];
    LineList lines = { 0, AGAIN_LINES_MOST, lineText };
    int slot = AGAIN_NO_SLOT, contextMade = 0, pageShown = 0, faulted = 0, slept = 0;
    LendWhy why = {};
    const ULONGLONG started = GetTickCount64();
    ULONGLONG waited = 0;
    for (;;) {
        AcquireSRWLockExclusive(&global_lendLock);
        AGAIN_TRY {
            if (!slept) {
                beginLendChange();
                AGAIN_TRY {
                    endDecisionContextsLocked(key);
                    if (atOnce)
                        closeReservationsLocked(story,
                                                found == AGAIN_TARGET_FOUND ? target.save : 0);
                }
                AGAIN_EXCEPT { faulted = 1; }
                endLendChange();
                pageShown = !atOnce && global_pageShown;
            }
            if (!faulted && found == AGAIN_TARGET_FOUND && !pageShown) {
                slot = backupLendLocked(&target, AGAIN_PURPOSE_LENS, key, from, &lines, &why);
                LendRecord* lend = slot >= 0 ? lendAt(story, slot) : nullptr;
                if (lend) {
                    beginLendChange();
                    AGAIN_TRY {
                        contextMade = addContext(AGAIN_CONTEXT_DECISION, from, key, top, story,
                                                 slot, target.save);
                        if (contextMade && !atOnce && !target.active)
                            adjustCountLocked(lend, worker);
                    }
                    AGAIN_EXCEPT { faulted = 1; }
                    endLendChange();
                }
            }
        }
        AGAIN_EXCEPT { faulted = 1; }
        ReleaseSRWLockExclusive(&global_lendLock);
        const ULONGLONG spent = elapsedSince(GetTickCount64(), started);
        if (!atOnce || faulted || found != AGAIN_TARGET_FOUND || pageShown
            || slot != AGAIN_NO_SLOT || spent >= AGAIN_LIST_WAIT_MOST || !syncClearsCause(&why)) {
            waited = slept ? spent : 0;
            break;
        }
        Sleep(AGAIN_LIST_WAIT_STEP);
        slept = 1;
        gatherSlotFacts(story, target.save, &target.facts);
    }
    const char* const place = target.active ? "over" : "in";
    const char* const abandoned = atOnce && target.used >= AGAIN_NUMBERED
                                ? "; the load or new game asked for did not go ahead" : "";
    char words[AGAIN_LINE_BYTES], wait[96];
    whyWords(&why, words, sizeof(words));
    waitWords(waited, wait, sizeof(wait));
    if (faulted)
        faultLine(&global_backupFaulted, "work at an automatic backup's decision");
    else if (found == AGAIN_TARGET_FULL)
        addLine(&lines, "no automatic backup of %s was made, since Save Games 1 to 50 are all "
                "in use%s", storyNameOf(story), abandoned);
    else if (found == AGAIN_TARGET_FOUND && pageShown)
        addLine(&lines, "the automatic backup of %s was not made %s Save Game %d, since the save "
                "page was showing", storyNameOf(story), place, target.save);
    else if (found == AGAIN_TARGET_FOUND && slot == AGAIN_NO_SLOT)
        addLine(&lines, "the automatic backup of %s was not made %s Save Game %d, since %s%s%s",
                storyNameOf(story), place, target.save, words, wait, abandoned);
    else if (found == AGAIN_TARGET_FOUND && slot >= 0 && !contextMade)
        addLine(&lines, "the automatic backup of %s was not made %s Save Game %d, since the mod "
                "had no room left to follow it%s", storyNameOf(story), place, target.save,
                abandoned);
    writeLines(&lines);
}

#define AGAIN_BACKUP_AFTER_AUTOSAVE 0
#define AGAIN_BACKUP_AT_ONCE        1

static void backupDeciding(void* registers, void* user) {
    if (!global_backupsPlaced) return;
    AGAIN_TRY { decidingBackup(registers, (int)(intptr_t)user == AGAIN_BACKUP_AT_ONCE); }
    AGAIN_EXCEPT { faultLine(&global_backupFaulted, "work at an automatic backup's decision"); }
}

static void countChecking(void* registers) {
    const int32_t used = (int32_t)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RDI);
    if (used < AGAIN_NUMBERED || !backupsAllowed()) return;
    const uint32_t bits = (uint32_t)loaderHookRegister(
        registers, global_game == AGAIN_GAME_PART_TWO ? LOADER_REGISTER_R14 : LOADER_REGISTER_RBP);
    if (!bits || (bits & (bits - 1))) return;
    int value = 0;
    while (!((bits >> value) & 1u)) ++value;
    const int story = backupStoryOf(value);
    uint64_t worker = 0;
    if (story == AGAIN_NOT_HANDLED
        || !readQword(global_saveManager + global_saveLayout->managerWorker, &worker) || !worker)
        return;
    PlaythroughRecord record;
    BackupTarget target;
    if (!readPlaythroughRecord(&record)
        || backupTargetOf(story, &record, workerListOf(worker), &target) != AGAIN_TARGET_FOUND)
        return;
    char lineText[AGAIN_LINES_MOST][AGAIN_LINE_BYTES];
    LineList lines = { 0, AGAIN_LINES_MOST, lineText };
    int slot = AGAIN_NO_SLOT, faulted = 0, slept = 0;
    LendWhy why = {};
    const uint64_t key = currentKey();
    const ULONGLONG started = GetTickCount64();
    ULONGLONG waited = 0;
    for (;;) {
        AcquireSRWLockExclusive(&global_lendLock);
        AGAIN_TRY {
            slot = backupLendLocked(&target, AGAIN_PURPOSE_RESERVATION, key, AGAIN_FROM_FRAME,
                                    &lines, &why);
        }
        AGAIN_EXCEPT { faulted = 1; }
        ReleaseSRWLockExclusive(&global_lendLock);
        const ULONGLONG spent = elapsedSince(GetTickCount64(), started);
        if (faulted || slot != AGAIN_NO_SLOT || spent >= AGAIN_LIST_WAIT_MOST
            || !syncClearsCause(&why)) {
            waited = slept ? spent : 0;
            break;
        }
        Sleep(AGAIN_LIST_WAIT_STEP);
        slept = 1;
        gatherSlotFacts(story, target.save, &target.facts);
    }
    if (faulted) {
        faultLine(&global_countFaulted, "work at the game's check of room for a backup");
    } else if (slot >= 0) {
        loaderHookSetRegister(registers, LOADER_REGISTER_RDI, AGAIN_NUMBERED - 1);
    } else if (slot == AGAIN_NO_SLOT && !InterlockedExchange(&global_reserveLined, 1)) {
        char words[AGAIN_LINE_BYTES], wait[96];
        whyWords(&why, words, sizeof(words));
        waitWords(waited, wait, sizeof(wait));
        addLine(&lines, "the game's check before a load or new game found no room for its "
                "backup %s Save Game %d of %s, since %s%s; the game asks as it would without "
                "the mod", target.active ? "over" : "in", target.save, storyNameOf(story),
                words, wait);
    }
    writeLines(&lines);
}

static void backupCountChecked(void* registers, void*) {
    if (!global_backupsPlaced) return;
    AGAIN_TRY { countChecking(registers); }
    AGAIN_EXCEPT {
        faultLine(&global_countFaulted, "work at the game's check of room for a backup");
    }
}


typedef int (*PartOneLookup)(const char* name, const int* story);
typedef int (*PartTwoLookup)(const char* name, const int* story, char prefix);

static int askLookup(const char* name, int value, int* answer) {
    int ok = 0;
    AGAIN_TRY {
        *answer = global_game == AGAIN_GAME_PART_TWO
                ? ((PartTwoLookup)(uintptr_t)global_lookup)(name, &value, 0)
                : ((PartOneLookup)(uintptr_t)global_lookup)(name, &value);
        ok = 1;
    }
    AGAIN_EXCEPT { ok = 0; }
    return ok;
}

static int selfTest(char* why, size_t room) {
    unsigned char debugFolders = 0;
    if (!readByte(global_debugFoldersAt, &debugFolders)) {
        formatInto(why, room, "the game's debug switch of its save folders could "
                   "not be read");
        return -1;
    }
    if (debugFolders) return 0;
    int value[AGAIN_STORIES] = { 0, 1 };
    if (global_game == AGAIN_GAME_PART_ONE) {
        unsigned leftBehind = 0;
        if (!readDword(global_leftBehindValueAt, &leftBehind) || leftBehind == 0) {
            formatInto(why, room, "the game's story value of Left Behind could not "
                       "be read, or is the main story's");
            return -1;
        }
        value[1] = (int)leftBehind;
    }
    InterlockedExchange64(&global_selfTestKey, (LONG64)currentKey());
    int result = 1;
    for (int s = 0; s < AGAIN_STORIES && result > 0; ++s) {
        if (storyIndexOf(value[s]) != s) {
            formatInto(why, room, "the story values of %s were not told apart",
                       storyNameOf(s));
            result = -1;
            break;
        }
        for (int j = 0; j < AGAIN_TABLE_ENTRIES + AGAIN_STORIES && result > 0; ++j) {
            char name[AGAIN_NAME_BYTES];
            const char* suffix = j < AGAIN_TABLE_ENTRIES
                               ? global_gameSuffix[s][j]
                               : global_extraSuffix[j - AGAIN_TABLE_ENTRIES][0];
            const int expected = j < AGAIN_TABLE_ENTRIES ? j : AGAIN_NO_SLOT;
            int answer = 0;
            formatInto(name, sizeof(name), "%s%s", saveFolderPrefix, suffix);
            if (!askLookup(name, value[s], &answer)) {
                formatInto(why, room, "the game's lookup of the save folder %s of "
                           "%s faulted", name, storyNameOf(s));
                result = -1;
            } else if (answer != expected) {
                formatInto(why, room, "the game's lookup answered %d for the save "
                           "folder %s of %s, where %d was expected", answer, name,
                           storyNameOf(s), expected);
                result = -1;
            }
        }
    }
    InterlockedExchange64(&global_selfTestKey, 0);
    for (int s = 0; s < AGAIN_STORIES && result > 0; ++s)
        for (int j = 0; j < AGAIN_TABLE_ENTRIES && result > 0; ++j) {
            uint64_t held = 0;
            if (!readQword(tableEntryAt(s, j), &held) || held != global_gamePointer[s][j]) {
                formatInto(why, room, "the game's table of save folders of %s was "
                           "changed at the folder %s%s", storyNameOf(s),
                           saveFolderPrefix, global_gameSuffix[s][j]);
                result = -1;
            }
        }
    return result;
}

static size_t windowsPathOf(const char* text, wchar_t* out, size_t room) {
    size_t n = 0;
    for (const unsigned char* at = (const unsigned char*)text; *at; ) {
        unsigned unit = 0;
        int follow = 0;
        if (at[0] < 0x80) unit = at[0];
        else if ((at[0] & 0xE0) == 0xC0) { unit = at[0] & 0x1Fu; follow = 1; }
        else if ((at[0] & 0xF0) == 0xE0) { unit = at[0] & 0x0Fu; follow = 2; }
        else if ((at[0] & 0xF8) == 0xF0) { unit = at[0] & 0x07u; follow = 3; }
        else return 0;
        for (int i = 1; i <= follow; ++i) {
            if ((at[i] & 0xC0) != 0x80) return 0;
            unit = (unit << 6) | (at[i] & 0x3Fu);
        }
        at += 1 + follow;
        if (unit < 0x20 || unit > 0x10FFFF) return 0;
        if (unit >= 0x10000) {
            if (n + 3 >= room) return 0;
            unit -= 0x10000;
            out[n++] = (wchar_t)(0xD800 + (unit >> 10));
            out[n++] = (wchar_t)(0xDC00 + (unit & 0x3FFu));
            continue;
        }
        if (n + 2 >= room) return 0;
        out[n++] = unit == '/' ? L'\\' : (wchar_t)unit;
    }
    out[n] = 0;
    return n;
}

static int readText(uint64_t at, char* out, size_t room) {
    if (!room) return 0;
    out[0] = 0;
    for (size_t n = 0; n < room; ++n) {
        unsigned char c = 0;
        if (!readByte(at + n, &c)) break;
        out[n] = (char)c;
        if (!c) return 1;
    }
    out[0] = 0;
    return 0;
}

static int readPaths(char* why, size_t room) {
    static char savedata[AGAIN_SAVEDATA_TEXT_BYTES];
    static char gamedata[2 * AGAIN_SAVEDATA_TEXT_BYTES + 16];
    if (!readText(global_savedataTextAt, savedata, sizeof(savedata))) {
        formatInto(why, room, "the game's savedata folder could not be read");
        return -1;
    }
    if (!savedata[0]) return 0;
    if (global_game == AGAIN_GAME_PART_ONE) {
        static const char savedataPart[] = "savedata";
        const char* last = strrchr(savedata, '/');
        if (!last || strcmp(last + 1, savedataPart) != 0) {
            formatInto(why, room, "the game's savedata folder does not end in %s",
                       savedataPart);
            return -1;
        }
        formatInto(gamedata, sizeof(gamedata), "%.*s/gamedata",
                   (int)(last - savedata), savedata);
    } else {
        static char root[AGAIN_SAVEDATA_TEXT_BYTES];
        static char user[AGAIN_SAVEDATA_TEXT_BYTES];
        if (!readText(global_gamedataRootTextAt, root, sizeof(root))
            || !readText(global_gamedataUserAt, user, sizeof(user))) {
            formatInto(why, room, "the game's gamedata folder could not be read");
            return -1;
        }
        if (!root[0]) return 0;
        if (user[0]) formatInto(gamedata, sizeof(gamedata), "%s/%s/gamedata", root, user);
        else formatInto(gamedata, sizeof(gamedata), "%s/gamedata", root);
    }
    if (!windowsPathOf(savedata, global_savedataPath, AGAIN_PATH_CHARACTERS)
        || !gamedata[0]
        || !windowsPathOf(gamedata, global_gamedataPath, AGAIN_PATH_CHARACTERS)) {
        formatInto(why, room, "the game's savedata and gamedata folders are not "
                   "paths the mod can use");
        return -1;
    }
    InterlockedExchange(&global_pathsKnown, 1);
    return 1;
}


#define AGAIN_WRITTEN_BYTES        32
#define AGAIN_NUMBER_TEXT_BYTES    24
#define AGAIN_PARAMS_BYTES         4096
#define AGAIN_ROOT_NAME_BYTES      0x20
#define AGAIN_STATE_PENDING        0x08
#define AGAIN_STATE_RECORD         0x10
#define AGAIN_STATE_RECORD_ID      0x18
#define AGAIN_STATE_CHANGE_JUMP    0x07
#define AGAIN_RECORD_LOAD_BYTES    0x07
#define AGAIN_KIND_STORE_BYTES     0x06
#define AGAIN_KIND_BACKUP_THEN_LOAD 4u
#define AGAIN_STEP_HELD            0x7FFFFFFFu
#define AGAIN_START_STEP           8u
#define AGAIN_ROOT_PURPOSE         0x04
#define AGAIN_PRESS_ID_AT          0x02
#define AGAIN_PART_TWO_MANAGER_READ 0x03
#define AGAIN_PURPOSE_BACKUP_FIRST 0u
#define AGAIN_PURPOSE_NO_BACKUP    1u
#define AGAIN_NO_AUTOSAVE_SLOT     0xFFFFFFFFu
#define AGAIN_CREATE_NEW_SAVE      1u
#define AGAIN_CREATE_NEW_GAME_PLUS 2u
#define AGAIN_CHECKPOINT_GAMEPLAY  0x10
#define AGAIN_CHECKPOINT_RECORDS   0x48
#define AGAIN_CHECKPOINT_COMPLETED 0x64
#define AGAIN_NOT_COMPLETED        0xFFFFFFFFu
#define AGAIN_RECORDS_MOST         48u
#define AGAIN_WRITER_DISPLACEMENT  0x03
#define AGAIN_WRITER_LOAD_BYTES    0x07
#define AGAIN_ANY_SAVE_WAIT        300000ull
#define AGAIN_PART_ONE_CREATE_AT   0x30
#define AGAIN_PART_TWO_START_INFO  0x28
#define AGAIN_START_INFO_CREATE    0x04
#define AGAIN_CANDIDATE_WAIT       600000ull
#define AGAIN_PENDING_WAIT         300000ull
#define AGAIN_START_WAIT           10000ull
#define AGAIN_LOADED_WAIT          10000ull
#define AGAIN_BOX_YES              1
#define AGAIN_BOX_SELECT           2
#define AGAIN_BOX_OK               1
#define AGAIN_BOX_BUTTONS          2
#define AGAIN_BOX_BUTTONS_MOST     3
#define AGAIN_SELECT_SAVE_LEAST    2
#define AGAIN_CODE_BYTE            5
#define AGAIN_CODE_DIGITS          12
#define AGAIN_COMPLETE_BIT         0x04u
#define AGAIN_NEW_GAME_PLUS_BIT    0x01u
#define AGAIN_FULL_LOADOUT_BIT     0x20u
#define AGAIN_CANDIDATES           2
#define AGAIN_GAME_INFO_TABLE_READ 0x02
#define AGAIN_LIST_CLOSED_JUMP     0x03

#define AGAIN_OFFER_GAME    0
#define AGAIN_OFFER_LOAD    1
#define AGAIN_OFFER_RESTORE 2
#define AGAIN_OFFER_NONE    3
#define AGAIN_OFFER_NEWEST  4

#define AGAIN_AUTOSAVE_UNREAD   (-1)
#define AGAIN_AUTOSAVE_AT_ONCE  0
#define AGAIN_AUTOSAVE_GAME     1
#define AGAIN_AUTOSAVE_COPY     2
#define AGAIN_AUTOSAVE_QUESTION 3

#define AGAIN_ASK_LOAD 0
#define AGAIN_ASK_LIST 1

#define AGAIN_PENDING_NONE    0
#define AGAIN_PENDING_ASKED   1
#define AGAIN_PENDING_LOADING 2
#define AGAIN_PENDING_STARTED 3
#define AGAIN_PENDING_RUNNING 4
#define AGAIN_PENDING_LOADED  5

typedef void (*MessageBoxAnswered)(int answer, void* context);
typedef int  (*MessageBoxShower)(const char* title, const char* question, int buttonCount,
                                 const char* const* buttonWords, int focusedButton,
                                 MessageBoxAnswered answered, void* context);
typedef char (*PartOneOfferTest)(void);
typedef char (*PartTwoOfferTest)(uint64_t root);
typedef char (*RootQuestion)(uint64_t root, int value);
typedef char (*RootStateChange)(uint64_t root);
typedef char (*RootKindChange)(uint64_t root, unsigned kind);
typedef char (*RootPurposeChange)(uint64_t root, unsigned purpose);
typedef char (*BackupRoomTest)(uint64_t manager, unsigned mask, char beforeLoad);
typedef void (*NewGameStep)(uint64_t root, int step);
typedef void (*RecordWriter)(uint64_t id, uint64_t unused);

static const char* const newGamePlusButtonName = "actualNewGamePlusButton";
static const char* const idleStateName = "Idle";
static const char* const hidingStateName = "Hiding";
static const char* const loadingStateName = "Loading";
static const char* const savingStateName = "Saving";
static const char* const selectingStateName = "SelectingSlot";
static const char* const frameworkFileName = "mod_menu_framework.dll";
static const char* const messageBoxExportName = "ModMenuShowMessageBox";
static const char* const newGamePlusFileName = "i_would_do_it_all_over_again_new_game_plus.ini";
static const char* const newGamePlusTitle[AGAIN_STORIES] = {
    "NEW GAME+", "NEW GAME+: CHRONOLOGICAL",
};
static const char* const newGamePlusButtonWords[AGAIN_BOX_BUTTONS] = { "YES", "NO" };
static const char* const selectSaveButtonWords[AGAIN_BOX_BUTTONS_MOST] = {
    "YES", "SELECT SAVE", "NO",
};
static const char* const overwriteTitle = "OVERWRITE AUTOSAVE";
static const char* const overwriteQuestion =
    "Proceeding will overwrite your current autosave file. Are you sure you want to proceed?";
static const char* const overwriteButtonWords[AGAIN_BOX_BUTTONS] = { "OK", "CANCEL" };
static const char* const storySection[AGAIN_STORIES] = { "mainStory", "chronologicalStory" };
static const char* const boxRefusedCharacters = "|<>&[]";
static const wchar_t* const keptFolderName[AGAIN_STORIES] = {
    L"MainStoryCompletedSave", L"ChronologicalStoryCompletedSave",
};
static const wchar_t* const copyingFolderName = L"CompletedSaveCopying";
static const wchar_t* const paramsFileName = L"params.json";
static const wchar_t* const saveDataFileName = L"USR-DATA";

static const char* const partOneStateTestCode =
    "48 8B 89 A0 00 00 00 33 C0 48 85 C9 74 13 48 8B 09 48 85 C9 74 0B 48 8B 41 10 48 39 50 "
    "18 0F 94 C0 C3";
static const char* const partTwoStateTestCode =
    "48 8B 81 98 00 00 00 48 85 C0 74 14 48 8B 00 48 85 C0 74 0C 48 8B 40 10 48 39 50 18 0F "
    "94 C0 C3";
static const char* const partOneGoToStateCode =
    "48 89 5C 24 08 57 48 83 EC 20 48 83 B9 A0 00 00 00 00";
static const char* const partTwoGoToStateCode =
    "48 89 5C 24 08 57 48 83 EC 20 48 83 B9 98 00 00 00 00";
static const char* const stateChangeCode = "48 8D 15 ?? ?? ?? ?? E9 ?? ?? ?? ??";
static const char* const stateRecordCode = "48 8D 15";
static const char* const partOneSavingChangeCode = "89 91 98 0A 00 00 48 8D 15";
static const char* const partTwoSavingChangeCode = "89 91 1C 0A 00 00 48 8D 15";
static const char* const partOneBackupRoomCode =
    "48 89 5C 24 18 55 56 57 48 83 EC 70 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 60 33 FF 8B "
    "EA 48 8B F1 45 84 C0 75 58 48 39 B9 D8 05 00 00";
static const char* const partTwoBackupRoomCode =
    "48 89 5C 24 18 48 89 74 24 20 55 57 41 56 48 8B EC 48 83 EC 70 48 8B 05 ?? ?? ?? ?? 48 33 "
    "C4 48 89 45 F8 33 FF 44 8B F2 48 8B F1 45 84 C0 75 6E";
static const char* const partOneSelectingChangeCode = "89 91 9C 0A 00 00 48 8D 15";
static const char* const partTwoSelectingChangeCode = "89 91 20 0A 00 00 48 8D 15";
static const char* const partOneListClosedTestCode = "83 FD 02 0F 84";
static const char* const partTwoListClosedTestCode = "83 FE 02 0F 84";
static const char* const gameTableGetterCode = "8B C1 48 8D 0D ?? ?? ?? ?? 48 8B 04 C1 C3";

struct NewGamePlusLayout {
    uint32_t    backedUpMask;
    uint32_t    stateMachine;
    uint32_t    mainMenuSlot;
    uint32_t    mainMenuTest;
    uint32_t    stateTest;
    uint32_t    completionReturn;
    unsigned    buttonReturnAt;
    unsigned    buttonCallAt;
    int         idRegister;
    int         rootRegister;
    int         sourceRegister;
    const char* stateTestCode;
    const char* goToStateCode;
    uint32_t    rootMode;
    uint32_t    rootChapter;
    uint32_t    lastStep;
    uint32_t    loadingChange;
    uint32_t    savingChange;
    uint32_t    backupRoomTest;
    uint32_t    idleRecord;
    uint32_t    pictureReturn;
    uint32_t    hidingReturn;
    unsigned    hidingReturnAt;
    int         hidingRootRegister;
    const char* savingChangeCode;
    const char* backupRoomCode;
    uint32_t    selectingChange;
    const char* selectingChangeCode;
    unsigned    listClosedTestBack;
    const char* listClosedTestCode;
    int         listRootRegister;
    uint32_t    choiceDifficulty;
    uint32_t    choiceParts;
    unsigned    gameInfoAt;
    unsigned    testGameInfoAt;
    uint32_t    heldDifficulty;
    unsigned    recordTableAt;
    unsigned    recordGameplayAt;
    int         recordGameplayEnd;
    uint32_t    recordCount;
};

static const NewGamePlusLayout partOneNewGamePlusLayout = {
    0x5F8, 0xA0, 0x458, 0x01C8CCC0u, 0x01EF9174u, 0x0060D8E3u,
    0x00, 0x05, LOADER_REGISTER_RAX, LOADER_REGISTER_R15, -1,
    partOneStateTestCode, partOneGoToStateCode,
    0x3C76C, 0x3C768, 10, 0x0127B5A0u, 0x0127B5ACu, 0x0060BF20u, 0x036410B0u, 0x01C894B5u,
    0, 0x00, LOADER_REGISTER_RBX,
    partOneSavingChangeCode, partOneBackupRoomCode,
    0x0127B5C0u, partOneSelectingChangeCode, 0x9D, partOneListClosedTestCode, LOADER_REGISTER_RSI,
    0x40A0, 0x4760, 0x1C, 0x09,
    0x409C, 0x3D, 0x49, 7, 0xDA700,
};

static const NewGamePlusLayout partTwoNewGamePlusLayout = {
    0x5CC, 0x98, 0x430, 0x00FED3C0u, 0x01341430u, 0x01B87568u,
    0x28, 0x08, LOADER_REGISTER_RSI, LOADER_REGISTER_R14, LOADER_REGISTER_R12,
    partTwoStateTestCode, partTwoGoToStateCode,
    0xB0DB0, 0xB0DAC, 11, 0x0033C660u, 0x0033C680u, 0x01B84520u, 0x035D3F18u, 0x00FE9F2Cu,
    0x0033CECCu, 0x28, LOADER_REGISTER_RDI,
    partTwoSavingChangeCode, partTwoBackupRoomCode,
    0x0033C6A0u, partTwoSelectingChangeCode, 0x98, partTwoListClosedTestCode, LOADER_REGISTER_RDI,
    0x40C8, 0x4824, 0x18, 0x0D,
    0x40C4, 0x5F, 0x6B, 8, 0xD7D00,
};

struct CompletedSave {
    int       present;
    char      folder[AGAIN_NAME_BYTES];
    char      saveName[AGAIN_SAVE_NAME_BYTES];
    char      written[AGAIN_WRITTEN_BYTES];
    ULONGLONG size;
};

struct SaveCandidate {
    int       present;
    char      folder[AGAIN_NAME_BYTES];
    ULONGLONG time;
};

struct StoryOffer {
    CompletedSave remembered;
    CompletedSave lastLoaded;
    ULONGLONG     lastLoadedTime;
    CompletedSave kept;
    CompletedSave copyFailed;
    int           heldValid;
    char          heldFolder[AGAIN_NAME_BYTES];
    SaveCandidate candidate[AGAIN_CANDIDATES];
};

struct OfferFacts {
    int remembered;
    int holds;
    int kept;
    int held;
    int newest;
    int ready;
    int freeNumber;
    int carriable;
    int completedOnDisk;
};

struct BoxOffer {
    int           present;
    LONG          generation;
    int           kind;
    int           story;
    int           number;
    int           buttons;
    int           anySave;
    uint64_t      root;
    CompletedSave save;
    ChoiceCopy    choices;
};

struct SelectMark {
    int       present;
    int       consent;
    ULONGLONG time;
    BoxOffer  offer;
};

struct OverwriteAsk {
    int      present;
    LONG     generation;
    int      kind;
    BoxOffer offer;
};

struct CopyJob {
    int           queued;
    int           story;
    CompletedSave save;
};

struct NumberFacts {
    int numberedFree[AGAIN_NUMBERED];
    int extraFree;
};

struct AnySaveStart {
    int       armed;
    int       story;
    char      folder[AGAIN_NAME_BYTES];
    char      saveName[AGAIN_SAVE_NAME_BYTES];
    ULONGLONG time;
};

static const NewGamePlusLayout* global_newGamePlusLayout = nullptr;
static SRWLOCK        global_newGamePlusLock = SRWLOCK_INIT;
static SRWLOCK        global_newGamePlusFileLock = SRWLOCK_INIT;
static StoryOffer     global_storyOffer[AGAIN_STORIES];
static BoxOffer       global_boxOffer;
static PendingLoad    global_pendingLoad;
static CopyJob        global_copyJob;
static volatile LONG  global_copyRunning = 0;
static volatile LONG  global_newGamePlusPlaced = 0;
static volatile LONG  global_newGamePlusOffered[AGAIN_STORIES];
static volatile LONG  global_boxGeneration = 0;
static volatile LONG64 global_messageBoxShower = 0;
static ULONGLONG      global_showerLookedTime = 0;
static int            global_showerLooks = 0;
static ULONGLONG      global_offerCheckTime = 0;
static uint64_t       global_newGamePlusId = 0;
static uint64_t       global_idleId = 0;
static uint64_t       global_offerTest = 0;
static uint64_t       global_mainStoryAt = 0;
static uint64_t       global_buttonReturn = 0;
static uint64_t       global_completionReturn = 0;
static uint64_t       global_pictureReturn = 0;
static uint64_t       global_hidingReturn = 0;
static uint64_t       global_newGameStep = 0;
static uint64_t       global_loadingChange = 0;
static uint64_t       global_savingChange = 0;
static uint64_t       global_backupRoomTest = 0;
static uint64_t       global_idleRecord = 0;
static volatile LONG  global_stepPassing = 0;
static volatile LONG  global_stepFaulted = 0;
static volatile LONG  global_hidingFaulted = 0;
static volatile LONG  global_newGamePlusPressFaulted = 0;
static volatile LONG  global_answerFaulted = 0;
static volatile LONG  global_buttonFaulted = 0;
static volatile LONG  global_loadSeenFaulted = 0;
static volatile LONG  global_startSeenFaulted = 0;
static volatile LONG  global_copyFaulted = 0;
static volatile LONG  global_offerFileLined = 0;
static volatile LONG  global_showerLined = 0;
static char           global_newGamePlusPath[MAX_PATH];
static wchar_t        global_modFolderPath[MAX_PATH];
static volatile LONG  global_completedSavesGone[AGAIN_STORIES];
static volatile LONG  global_searchRunning[AGAIN_STORIES];
static volatile LONG  global_searchFaulted = 0;
static volatile LONG  global_searchLined = 0;
static SelectMark     global_selectMark;
static OverwriteAsk   global_overwriteAsk;
static uint64_t       global_selectingChange = 0;
static uint64_t       global_gameInfoAt = 0;
static volatile LONG  global_selectSavePlaced = 0;
static volatile LONG  global_newestFound[AGAIN_STORIES];
static volatile LONG  global_selectFaulted = 0;
static volatile LONG  global_overwriteFaulted = 0;
static volatile LONG  global_pickFaulted = 0;
static volatile LONG  global_listClosedFaulted = 0;
static volatile LONG  global_choicesLined = 0;
static AnySaveStart   global_anySaveStart;
static volatile LONG  global_anySavePlaced = 0;
static volatile LONG  global_recordWriting = 0;
static volatile LONG  global_searchAnySave[AGAIN_STORIES];
static uint64_t       global_recordWriter = 0;
static uint64_t       global_gameSaveAt = 0;

static uint64_t recordStoreAt(void) {
    return global_gameSaveAt ? global_gameSaveAt + AGAIN_CHECKPOINT_RECORDS : 0;
}

static int newGamePlusStory(int story) {
    return story == 0 || (story == 1 && global_game == AGAIN_GAME_PART_TWO);
}

static int newGamePlusStoryOf(unsigned value) {
    if (global_game == AGAIN_GAME_PART_ONE) {
        unsigned mainStory = 0;
        return readDword(global_mainStoryAt, &mainStory) && value == mainStory ? 0
                                                                               : AGAIN_NOT_HANDLED;
    }
    const int story = storyIndexOf((int)value);
    return story == 0 || story == 1 ? story : AGAIN_NOT_HANDLED;
}

static int newGamePlusStoryNow(void) {
    unsigned value = 0;
    return readDword(global_saveStoryNowAt, &value) ? newGamePlusStoryOf(value) : AGAIN_NOT_HANDLED;
}

static int anySaveOn(void) {
    return global_anySavePlaced && global_anySave;
}

static const CompletedSave* offerSourceOf(const StoryOffer* offer, int anySave) {
    return anySave && offer->lastLoaded.present ? &offer->lastLoaded : &offer->remembered;
}

static char boxCharacter(char c) {
    const unsigned char u = (unsigned char)c;
    if (u < 0x20 || u > 0x7E || strchr(boxRefusedCharacters, c)) return '?';
    return c;
}

static const char* jsonTextAfter(const char* text, const char* key) {
    const char* at = strstr(text, key);
    return at ? at + strlen(key) : nullptr;
}

static int hexadecimalValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static int paramsFacts(const char* text, unsigned* code, char* name, size_t room) {
    *code = 0;
    if (room) name[0] = 0;
    const char* title = jsonTextAfter(text, "\"subTitle\":\"");
    const char* detail = jsonTextAfter(text, "\"detail\":\"");
    if (!title || !detail || room < 2) return 0;
    size_t used = 0;
    for (const char* at = title; *at && *at != '"' && used + 1 < room; ++at) {
        char c = *at;
        if (c == '\\') {
            ++at;
            if (!*at) break;
            if (*at == 'u') {
                for (int k = 0; k < 4 && at[1]; ++k) ++at;
                c = '?';
            } else {
                c = *at == 'n' || *at == 'r' || *at == 't' ? ' ' : *at;
            }
        }
        name[used++] = boxCharacter(c);
    }
    name[used] = 0;
    const char* open = nullptr;
    for (const char* at = detail; *at && *at != '"'; ++at) {
        if (*at == '\\' && at[1]) {
            ++at;
            continue;
        }
        if (*at == '[') open = at;
    }
    if (!open || !name[0]) return 0;
    for (int k = 1; k <= AGAIN_CODE_DIGITS; ++k)
        if (hexadecimalValue(open[k]) < 0) return 0;
    const int value = hexadecimalValue(open[1 + 2 * AGAIN_CODE_BYTE]) * 16
                    + hexadecimalValue(open[2 + 2 * AGAIN_CODE_BYTE]);
    *code = (unsigned)value;
    return 1;
}

static int offerOf(const OfferFacts* facts) {
    if (!facts->remembered && !facts->kept) return AGAIN_OFFER_GAME;
    if (facts->held) return AGAIN_OFFER_GAME;
    if (!facts->holds && facts->newest) {
        if (!facts->ready) return AGAIN_OFFER_NONE;
        return facts->carriable ? AGAIN_OFFER_NEWEST : AGAIN_OFFER_NONE;
    }
    if (!facts->holds && facts->completedOnDisk) return AGAIN_OFFER_GAME;
    if (!facts->ready) return AGAIN_OFFER_NONE;
    if (facts->remembered && facts->holds)
        return facts->carriable ? AGAIN_OFFER_LOAD : AGAIN_OFFER_NONE;
    if (facts->kept && facts->freeNumber)
        return facts->carriable ? AGAIN_OFFER_RESTORE : AGAIN_OFFER_NONE;
    return AGAIN_OFFER_NONE;
}

static int pressHeld(int boxShown, int gameShows) {
    return boxShown || !gameShows;
}

static int freeNumberOf(const NumberFacts* facts, int backupExpected) {
    int count = 0, firstFree = AGAIN_NO_SLOT, lastFree = AGAIN_NO_SLOT;
    for (int k = 0; k < AGAIN_NUMBERED; ++k) {
        if (!facts->numberedFree[k]) continue;
        if (!count++) firstFree = k;
        lastFree = k;
    }
    if (!backupExpected && count) return firstFree;
    if (count >= 2) return lastFree;
    return facts->extraFree >= AGAIN_FIRST_EXTRA ? facts->extraFree : AGAIN_NO_SLOT;
}

static int displayNumberOf(int number) {
    return number < AGAIN_NUMBERED ? number + 1 : number;
}

static void restoredSaveName(const char* kept, int number, int story, int game, char* out,
                             size_t room) {
    const char* digits = kept;
    while (*digits && (*digits < '0' || *digits > '9')) ++digits;
    if (*digits) {
        const char* after = digits;
        while (*after >= '0' && *after <= '9') ++after;
        if (formatInto(out, room, "%.*s%d%s", (int)(digits - kept), kept, number, after)) return;
    }
    if (game == AGAIN_GAME_PART_TWO)
        formatInto(out, room, "MANUAL SAVE %d%s", number, story ? " CHRONOLOGICAL" : "");
    else
        formatInto(out, room, "Save Game %d", number);
}

static unsigned loadPurposeOf(unsigned autosaveSlot, unsigned backedUp, unsigned storyValue) {
    if (autosaveSlot == AGAIN_NO_AUTOSAVE_SLOT || ((backedUp >> (storyValue & 31u)) & 1u))
        return AGAIN_PURPOSE_NO_BACKUP;
    return AGAIN_PURPOSE_BACKUP_FIRST;
}

static int backupExpectedNow(void) {
    unsigned autosaveSlot = AGAIN_NO_AUTOSAVE_SLOT, backedUp = 0, storyValue = 0;
    if (!readDword(global_saveStoryNowAt, &storyValue)
        || !readDword(global_saveManager + global_saveLayout->managerAutosaveSlot, &autosaveSlot)
        || !readDword(global_saveManager + global_newGamePlusLayout->backedUpMask, &backedUp))
        return 1;
    return loadPurposeOf(autosaveSlot, backedUp, storyValue) == AGAIN_PURPOSE_BACKUP_FIRST;
}

static int writtenText(const FILETIME* time, char* out, size_t room) {
    SYSTEMTIME utc, local;
    if (!FileTimeToSystemTime(time, &utc)
        || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local))
        return 0;
    return formatInto(out, room, "%04u-%02u-%02u %02u:%02u:%02u.%03u", local.wYear, local.wMonth,
                      local.wDay, local.wHour, local.wMinute, local.wSecond, local.wMilliseconds);
}

static int filePathIn(const wchar_t* folder, const wchar_t* file, wchar_t* out) {
    return _snwprintf_s(out, AGAIN_PATH_CHARACTERS, _TRUNCATE, L"%s\\%s", folder, file) >= 0;
}

static int modFolderPathOf(const wchar_t* name, wchar_t* out) {
    return global_modFolderPath[0] && filePathIn(global_modFolderPath, name, out);
}

static int saveFileFacts(const wchar_t* folderPath, char* written, ULONGLONG* size) {
    wchar_t path[AGAIN_PATH_CHARACTERS];
    WIN32_FILE_ATTRIBUTE_DATA data;
    written[0] = 0;
    *size = 0;
    if (!filePathIn(folderPath, saveDataFileName, path)
        || !GetFileAttributesExW(path, GetFileExInfoStandard, &data)
        || (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return 0;
    *size = ((ULONGLONG)data.nFileSizeHigh << 32) | data.nFileSizeLow;
    return writtenText(&data.ftLastWriteTime, written, AGAIN_WRITTEN_BYTES);
}

static int readParamsCode(const wchar_t* folderPath, unsigned* code, char* name, size_t room) {
    wchar_t path[AGAIN_PATH_CHARACTERS];
    char text[AGAIN_PARAMS_BYTES];
    *code = 0;
    name[0] = 0;
    if (!filePathIn(folderPath, paramsFileName, path)) return 0;
    const HANDLE file = CreateFileW(path, GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 0;
    DWORD got = 0;
    const BOOL read = ReadFile(file, text, (DWORD)sizeof(text) - 1, &got, nullptr);
    CloseHandle(file);
    if (!read) return 0;
    text[got] = 0;
    return paramsFacts(text, code, name, room);
}

static int readParamsFile(const wchar_t* folderPath, int* complete, char* name, size_t room) {
    unsigned code = 0;
    const int read = readParamsCode(folderPath, &code, name, room);
    *complete = read && (code & AGAIN_COMPLETE_BIT) != 0;
    return read;
}

static int sameSave(const CompletedSave* one, const CompletedSave* other) {
    return one->present && other->present && one->size == other->size
        && strcmp(one->written, other->written) == 0;
}

static int differentSave(const CompletedSave* one, const CompletedSave* other) {
    return !sameSave(one, other) || strcmp(one->folder, other->folder) != 0
        || strcmp(one->saveName, other->saveName) != 0;
}

static const char* suffixOfFolder(const char* folder, int story) {
    int number = 0;
    const int kind = classifyName(folder, story, &number);
    if (kind == AGAIN_NAME_NUMBERED || kind == AGAIN_NAME_AUTOSAVE)
        return global_gameSuffix[story][number];
    if (kind == AGAIN_NAME_EXTRA) return global_extraSuffix[story][number - AGAIN_FIRST_EXTRA];
    return nullptr;
}

static int rememberedHolds(int story, const CompletedSave* save) {
    const char* suffix = save->present ? suffixOfFolder(save->folder, story) : nullptr;
    wchar_t path[AGAIN_PATH_CHARACTERS];
    char written[AGAIN_WRITTEN_BYTES];
    ULONGLONG size = 0;
    return suffix && !stagedPresent(suffix)
        && savePathOf(global_savedataPath, save->folder, nullptr, path)
        && saveFileFacts(path, written, &size) && size == save->size
        && strcmp(written, save->written) == 0;
}

static int keptUsable(int story, const CompletedSave* kept) {
    wchar_t folder[AGAIN_PATH_CHARACTERS], params[AGAIN_PATH_CHARACTERS];
    char written[AGAIN_WRITTEN_BYTES];
    ULONGLONG size = 0, ignored = 0;
    return kept->present && modFolderPathOf(keptFolderName[story], folder)
        && filePathIn(folder, paramsFileName, params) && pathPresent(params, &ignored)
        && saveFileFacts(folder, written, &size) && size == kept->size
        && strcmp(written, kept->written) == 0;
}

static int completedOrUnknown(const char* name, const char* suffix, int anySave) {
    wchar_t folder[AGAIN_PATH_CHARACTERS], params[AGAIN_PATH_CHARACTERS];
    char saveName[AGAIN_SAVE_NAME_BYTES];
    ULONGLONG written = 0;
    int complete = 0;
    if (stagedPresent(suffix)) return 1;
    if (!savePathOf(global_savedataPath, name, nullptr, folder)
        || !filePathIn(folder, paramsFileName, params))
        return 1;
    if (!pathPresent(params, &written)) return 0;
    return !readParamsFile(folder, &complete, saveName, sizeof(saveName)) || complete || anySave;
}

static int completedKnown(const char* name, const char* suffix, int anySave) {
    wchar_t folder[AGAIN_PATH_CHARACTERS];
    char saveName[AGAIN_SAVE_NAME_BYTES];
    int complete = 0;
    return suffix && !stagedPresent(suffix)
        && savePathOf(global_savedataPath, name, nullptr, folder)
        && readParamsFile(folder, &complete, saveName, sizeof(saveName)) && (complete || anySave);
}

static void listedNameOf(int story, int entry, char* name, const char** suffix) {
    if (entry <= AGAIN_AUTOSAVE_ENTRY) {
        slotNameOf(story, entry, name);
        *suffix = global_gameSuffix[story][entry];
    } else {
        extraNameOf(story, entry, name);
        *suffix = global_extraSuffix[story][entry - AGAIN_FIRST_EXTRA];
    }
}

static int completedSaveCount(int story, int most, int anySave) {
    char name[AGAIN_NAME_BYTES];
    int count = 0;
    for (int entry = 0; entry < AGAIN_FIRST_EXTRA + AGAIN_EXTRAS && count < most; ++entry) {
        const char* suffix = nullptr;
        listedNameOf(story, entry, name, &suffix);
        if (completedOrUnknown(name, suffix, anySave)) ++count;
    }
    return count;
}

static int completedSaveOnDisk(int story, int anySave) {
    return completedSaveCount(story, 1, anySave) > 0;
}

static void numberedSaveName(int story, const char* folder, char* name, size_t room) {
    int number = 0;
    const int kind = classifyName(folder, story, &number);
    if (kind != AGAIN_NAME_NUMBERED && kind != AGAIN_NAME_EXTRA) return;
    char named[AGAIN_SAVE_NAME_BYTES];
    restoredSaveName(name, displayNumberOf(number), story, global_game, named, sizeof(named));
    if (named[0]) formatInto(name, room, "%s", named);
}

static int completedSaveIn(int story, const char* folder, int anySave, CompletedSave* out,
                           ULONGLONG* time) {
    memset(out, 0, sizeof(*out));
    *time = 0;
    const char* suffix = suffixOfFolder(folder, story);
    wchar_t path[AGAIN_PATH_CHARACTERS], data[AGAIN_PATH_CHARACTERS];
    int complete = 0;
    if (!suffix || stagedPresent(suffix)
        || !savePathOf(global_savedataPath, folder, nullptr, path)
        || !readParamsFile(path, &complete, out->saveName, sizeof(out->saveName))
        || !(complete || anySave)
        || !saveFileFacts(path, out->written, &out->size)
        || !filePathIn(path, saveDataFileName, data) || !pathPresent(data, time))
        return 0;
    numberedSaveName(story, folder, out->saveName, sizeof(out->saveName));
    formatInto(out->folder, sizeof(out->folder), "%s", folder);
    out->present = 1;
    return 1;
}

static int newestCompletedSave(int story, int anySave, CompletedSave* out) {
    memset(out, 0, sizeof(*out));
    ULONGLONG newest = 0;
    int found = 0;
    char name[AGAIN_NAME_BYTES];
    for (int entry = 0; entry < AGAIN_FIRST_EXTRA + AGAIN_EXTRAS; ++entry) {
        const char* suffix = nullptr;
        listedNameOf(story, entry, name, &suffix);
        CompletedSave one;
        ULONGLONG time = 0;
        if (!completedSaveIn(story, name, anySave, &one, &time) || (found && time <= newest))
            continue;
        *out = one;
        newest = time;
        found = 1;
    }
    return found;
}

static void CALLBACK searchCompletedSaves(PTP_CALLBACK_INSTANCE, void* context) {
    const int story = (int)((intptr_t)context / 2);
    const int anySave = (int)((intptr_t)context % 2);
    AGAIN_TRY {
        CompletedSave newest;
        const int found = newestCompletedSave(story, anySave, &newest);
        InterlockedExchange(&global_newestFound[story], found);
        InterlockedExchange(&global_completedSavesGone[story],
                            found || completedSaveOnDisk(story, anySave) ? 0 : 1);
        InterlockedExchange(&global_searchAnySave[story], anySave);
    }
    AGAIN_EXCEPT {
        InterlockedExchange(&global_newestFound[story], 0);
        InterlockedExchange(&global_completedSavesGone[story], 0);
        faultLine(&global_searchFaulted, "search for completed saves");
    }
    InterlockedExchange(&global_searchRunning[story], 0);
}

static void startCompletedSearch(int story, int anySave) {
    if (InterlockedCompareExchange(&global_searchRunning[story], 1, 0) != 0) return;
    if (TrySubmitThreadpoolCallback(searchCompletedSaves,
                                    (void*)(intptr_t)(story * 2 + (anySave ? 1 : 0)), nullptr))
        return;
    const DWORD error = GetLastError();
    InterlockedExchange(&global_searchRunning[story], 0);
    if (InterlockedExchange(&global_searchLined, 1)) return;
    char text[256];
    windowsErrorText(error, text, sizeof(text));
    writeLog("the search for completed saves of %s could not be started (%s), so the New Game "
             "Plus button does not show for the newest completed save or the mod's copy of the "
             "completed save", storyNameOf(story), text);
}

static int folderOfSlot(int story, int slot, char* out) {
    out[0] = 0;
    if (slot == AGAIN_AUTOSAVE_ENTRY) {
        slotNameOf(story, slot, out);
        return out[0] != 0;
    }
    if (slot < 0 || slot >= AGAIN_NUMBERED) return 0;
    int carried = 0;
    AcquireSRWLockShared(&global_lendLock);
    const LendRecord* lend = lendAt(story, slot);
    if (lend) carried = lend->save;
    ReleaseSRWLockShared(&global_lendLock);
    if (carried) extraNameOf(story, carried, out);
    else slotNameOf(story, slot, out);
    return out[0] != 0;
}

static int copyFolderFiles(const wchar_t* from, const wchar_t* to, const wchar_t* first,
                           DWORD* error) {
    wchar_t pattern[AGAIN_PATH_CHARACTERS], source[AGAIN_PATH_CHARACTERS];
    wchar_t target[AGAIN_PATH_CHARACTERS];
    *error = 0;
    if (first) {
        if (!filePathIn(from, first, source) || !filePathIn(to, first, target)) {
            *error = ERROR_FILENAME_EXCED_RANGE;
            return 0;
        }
        if (!CopyFileW(source, target, TRUE)) {
            *error = GetLastError();
            return 0;
        }
    }
    if (!filePathIn(from, L"*", pattern)) {
        *error = ERROR_FILENAME_EXCED_RANGE;
        return 0;
    }
    WIN32_FIND_DATAW found;
    const HANDLE search = FindFirstFileW(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) {
        *error = GetLastError();
        return 0;
    }
    int ok = 1;
    do {
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (first && _wcsicmp(found.cFileName, first) == 0) continue;
        if (!filePathIn(from, found.cFileName, source)
            || !filePathIn(to, found.cFileName, target)) {
            *error = ERROR_FILENAME_EXCED_RANGE;
            ok = 0;
        } else if (!CopyFileW(source, target, TRUE)) {
            *error = GetLastError();
            ok = 0;
        }
    } while (ok && FindNextFileW(search, &found));
    if (ok) {
        const DWORD last = GetLastError();
        if (last != ERROR_NO_MORE_FILES) {
            *error = last;
            ok = 0;
        }
    }
    FindClose(search);
    return ok;
}

static void removeFolderFiles(const wchar_t* path) {
    wchar_t pattern[AGAIN_PATH_CHARACTERS], file[AGAIN_PATH_CHARACTERS];
    if (!filePathIn(path, L"*", pattern)) return;
    WIN32_FIND_DATAW found;
    const HANDLE search = FindFirstFileW(pattern, &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (filePathIn(path, found.cFileName, file)) DeleteFileW(file);
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
    RemoveDirectoryW(path);
}

static void readOfferKey(const char* section, const char* key, char* out, size_t room) {
    GetPrivateProfileStringA(section, key, "", out, (DWORD)room, global_newGamePlusPath);
}

static void readCompletedSave(const char* section, const char* const* keys, int folderKept,
                              int story, CompletedSave* out) {
    char size[AGAIN_NUMBER_TEXT_BYTES];
    memset(out, 0, sizeof(*out));
    if (folderKept) readOfferKey(section, keys[0], out->folder, sizeof(out->folder));
    readOfferKey(section, keys[1], out->saveName, sizeof(out->saveName));
    readOfferKey(section, keys[2], out->written, sizeof(out->written));
    readOfferKey(section, keys[3], size, sizeof(size));
    for (char* at = out->saveName; *at; ++at) *at = boxCharacter(*at);
    out->size = _strtoui64(size, nullptr, 10);
    int number = 0;
    out->present = out->saveName[0] && out->written[0] && out->size
                && (!folderKept || classifyName(out->folder, story, &number) != AGAIN_NAME_NONE);
}

static const char* const rememberedKeys[4] = { "folder", "saveName", "written", "size" };
static const char* const keptKeys[4] = { "", "keptSaveName", "keptWritten", "keptSize" };
static const char* const lastLoadedKeys[4] = {
    "lastLoadedFolder", "lastLoadedSaveName", "lastLoadedWritten", "lastLoadedSize",
};

static void readOfferFile(void) {
    if (!global_newGamePlusPath[0]) return;
    AcquireSRWLockExclusive(&global_newGamePlusFileLock);
    for (int story = 0; story < AGAIN_STORIES; ++story) {
        if (!newGamePlusStory(story)) continue;
        CompletedSave remembered, lastLoaded, kept;
        readCompletedSave(storySection[story], rememberedKeys, 1, story, &remembered);
        readCompletedSave(storySection[story], lastLoadedKeys, 1, story, &lastLoaded);
        readCompletedSave(storySection[story], keptKeys, 0, story, &kept);
        AcquireSRWLockExclusive(&global_newGamePlusLock);
        global_storyOffer[story].remembered = remembered;
        global_storyOffer[story].lastLoaded = lastLoaded;
        global_storyOffer[story].lastLoadedTime = 0;
        global_storyOffer[story].kept = kept;
        ReleaseSRWLockExclusive(&global_newGamePlusLock);
    }
    ReleaseSRWLockExclusive(&global_newGamePlusFileLock);
}

static int writeCompletedSave(const char* section, const char* const* keys, int folderKept,
                              const CompletedSave* save) {
    char size[AGAIN_NUMBER_TEXT_BYTES];
    formatInto(size, sizeof(size), "%llu", save->present ? save->size : 0ull);
    return (!folderKept
            || WritePrivateProfileStringA(section, keys[0], save->present ? save->folder : "",
                                          global_newGamePlusPath))
        && WritePrivateProfileStringA(section, keys[1], save->present ? save->saveName : "",
                                      global_newGamePlusPath)
        && WritePrivateProfileStringA(section, keys[2], save->present ? save->written : "",
                                      global_newGamePlusPath)
        && WritePrivateProfileStringA(section, keys[3], save->present ? size : "",
                                      global_newGamePlusPath);
}

static void writeOfferFile(int story) {
    StoryOffer copy;
    AcquireSRWLockShared(&global_newGamePlusLock);
    copy = global_storyOffer[story];
    ReleaseSRWLockShared(&global_newGamePlusLock);
    AcquireSRWLockExclusive(&global_newGamePlusFileLock);
    const int written = global_newGamePlusPath[0]
        && writeCompletedSave(storySection[story], rememberedKeys, 1, &copy.remembered)
        && writeCompletedSave(storySection[story], lastLoadedKeys, 1, &copy.lastLoaded)
        && writeCompletedSave(storySection[story], keptKeys, 0, &copy.kept);
    ReleaseSRWLockExclusive(&global_newGamePlusFileLock);
    if (!written && !InterlockedExchange(&global_offerFileLined, 1))
        writeLog("the record of the completed saves could not be written into %s, so New Game "
                 "Plus remembers them only until the game is closed", newGamePlusFileName);
}

static void keepCompletedSave(const CopyJob* job) {
    const int story = job->story;
    wchar_t source[AGAIN_PATH_CHARACTERS], copying[AGAIN_PATH_CHARACTERS];
    wchar_t kept[AGAIN_PATH_CHARACTERS];
    char written[AGAIN_WRITTEN_BYTES], text[256];
    ULONGLONG size = 0;
    DWORD error = 0;
    const char* step = nullptr;
    text[0] = 0;
    if (!savePathOf(global_savedataPath, job->save.folder, nullptr, source)
        || !modFolderPathOf(copyingFolderName, copying)
        || !modFolderPathOf(keptFolderName[story], kept))
        step = "its folder's path could not be made";
    if (!step) {
        removeFolderFiles(copying);
        if (!CreateDirectoryW(copying, nullptr)) {
            error = GetLastError();
            step = "the mod's folder for the copy could not be made";
        }
    }
    if (!step && !copyFolderFiles(source, copying, nullptr, &error))
        step = "its files could not be copied";
    if (!step && (!saveFileFacts(source, written, &size) || size != job->save.size
                  || strcmp(written, job->save.written) != 0))
        step = "the save changed while it was copied";
    if (!step && (!saveFileFacts(copying, written, &size) || size != job->save.size
                  || strcmp(written, job->save.written) != 0))
        step = "the copy did not match the save";
    if (!step) {
        removeFolderFiles(kept);
        if (!MoveFileExW(copying, kept, 0)) {
            error = GetLastError();
            step = "the copy could not take the place of the earlier one";
        }
    }
    if (step) {
        removeFolderFiles(copying);
        if (error) windowsErrorText(error, text, sizeof(text));
        AcquireSRWLockExclusive(&global_newGamePlusLock);
        global_storyOffer[story].copyFailed = job->save;
        ReleaseSRWLockExclusive(&global_newGamePlusLock);
        writeLog("the completed save %s of %s was not copied into the mod's folder, since %s%s%s%s",
                 job->save.saveName, storyNameOf(story), step, error ? " (" : "", text,
                 error ? ")" : "");
        return;
    }
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    global_storyOffer[story].kept = job->save;
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    writeOfferFile(story);
}

static DWORD WINAPI keepCompletedSaves(LPVOID) {
    for (;;) {
        CopyJob job;
        AcquireSRWLockExclusive(&global_newGamePlusLock);
        job = global_copyJob;
        global_copyJob.queued = 0;
        ReleaseSRWLockExclusive(&global_newGamePlusLock);
        if (!job.queued) {
            InterlockedExchange(&global_copyRunning, 0);
            AcquireSRWLockShared(&global_newGamePlusLock);
            const int again = global_copyJob.queued;
            ReleaseSRWLockShared(&global_newGamePlusLock);
            if (!again || InterlockedCompareExchange(&global_copyRunning, 1, 0) != 0) return 0;
            continue;
        }
        AGAIN_TRY { keepCompletedSave(&job); }
        AGAIN_EXCEPT { faultLine(&global_copyFaulted, "work at copying a completed save"); }
    }
}

static void queueKeptCopy(int story, const CompletedSave* save) {
    int start = 0;
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    const int sameJob = (global_copyJob.queued || global_copyRunning)
                     && global_copyJob.story == story && sameSave(&global_copyJob.save, save);
    if (!sameJob && !sameSave(&global_storyOffer[story].copyFailed, save)) {
        global_copyJob.queued = 1;
        global_copyJob.story = story;
        global_copyJob.save = *save;
        start = InterlockedCompareExchange(&global_copyRunning, 1, 0) == 0;
    }
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    if (!start) return;
    const HANDLE thread = CreateThread(nullptr, 0, keepCompletedSaves, nullptr, 0, nullptr);
    if (thread) {
        CloseHandle(thread);
        return;
    }
    InterlockedExchange(&global_copyRunning, 0);
    char text[256];
    windowsErrorText(GetLastError(), text, sizeof(text));
    writeLog("the completed save %s of %s was not copied into the mod's folder, since its copy "
             "could not be started (%s)", save->saveName, storyNameOf(story), text);
}

static int messageBoxShowerFound(void) {
    return InterlockedCompareExchange64(&global_messageBoxShower, 0, 0) != 0;
}

static void findMessageBoxShower(ULONGLONG now) {
    if (messageBoxShowerFound()) return;
    if (global_showerLookedTime && elapsedSince(now, global_showerLookedTime) < AGAIN_LONG_WAIT)
        return;
    global_showerLookedTime = now;
    const HMODULE framework = GetModuleHandleA(frameworkFileName);
    const FARPROC shower = framework ? GetProcAddress(framework, messageBoxExportName) : nullptr;
    if (shower) {
        InterlockedExchange64(&global_messageBoxShower, (LONG64)(uintptr_t)shower);
        return;
    }
    if (++global_showerLooks >= 2 && !InterlockedExchange(&global_showerLined, 1))
        writeLog("New Game Plus is offered only where the game offers it, since the Mod Menu "
                 "Framework's ModMenuShowMessageBox was not found");
}

static int gatherNumberFacts(int story, NumberFacts* out) {
    memset(out, 0, sizeof(*out));
    out->extraFree = AGAIN_NO_SLOT;
    SaveSnapshot snapshot;
    ListFacts full;
    if (!readSaveSnapshot(&snapshot) || !snapshot.worker) return 0;
    const uint64_t list = workerListOf(snapshot.worker);
    if (!readListFacts(list, 0, story, 0, &full)) return 0;
    int folder[AGAIN_NUMBERED], staged[AGAIN_NUMBERED];
    for (int k = 0; k < AGAIN_NUMBERED; ++k) {
        char name[AGAIN_NAME_BYTES];
        slotNameOf(story, k, name);
        folder[k] = folderPresent(name);
        staged[k] = stagedPresent(global_gameSuffix[story][k]);
    }
    int read = 1;
    AcquireSRWLockShared(&global_lendLock);
    AGAIN_TRY {
        for (int k = 0; k < AGAIN_NUMBERED; ++k) {
            uint64_t held = 0;
            out->numberedFree[k] = !folder[k] && !staged[k] && full.index[k] < 0
                && readQword(tableEntryAt(story, k), &held) && held == global_gamePointer[story][k]
                && !lendAt(story, k) && !slotTouched(&snapshot, story, k)
                && !startInFlightFor(story, k) && !((snapshot.reloadMask >> k) & 1);
        }
    }
    AGAIN_EXCEPT { read = 0; }
    ReleaseSRWLockShared(&global_lendLock);
    if (!read) {
        memset(out->numberedFree, 0, sizeof(out->numberedFree));
        return 0;
    }
    out->extraFree = firstFreeExtra(story, list, 0);
    return 1;
}

static uint64_t rootFunction(uint64_t root, uint32_t slot, uint32_t rva) {
    uint64_t table = 0, function = 0;
    return root && readQword(root, &table) && readQword(table + slot, &function)
        && function == global_moduleBase + rva ? function : 0;
}

static int atMainMenu(uint64_t root) {
    const NewGamePlusLayout* layout = global_newGamePlusLayout;
    const uint64_t test = rootFunction(root, layout->mainMenuSlot, layout->mainMenuTest);
    return test && ((RootQuestion)(uintptr_t)test)(root, 0) != 0;
}

static int rootIdle(uint64_t root) {
    uint64_t machine = 0, current = 0, record = 0, id = 0, pending = 1;
    return readQword(root + global_newGamePlusLayout->stateMachine, &machine) && machine
        && readQword(machine, &current) && current
        && readQword(current + AGAIN_STATE_RECORD, &record)
        && readQword(record + AGAIN_STATE_RECORD_ID, &id) && id == global_idleId
        && readQword(machine + AGAIN_STATE_PENDING, &pending) && !pending;
}

static int gameOffersNewGamePlus(uint64_t root) {
    if (global_game == AGAIN_GAME_PART_TWO)
        return ((PartTwoOfferTest)(uintptr_t)global_offerTest)(root) != 0;
    return ((PartOneOfferTest)(uintptr_t)global_offerTest)() != 0 && newGamePlusStoryNow() == 0;
}

static int pendingLoadNow(int waiting) {
    const ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    if ((waiting && global_pendingLoad.phase < AGAIN_PENDING_STARTED)
        || (global_pendingLoad.phase != AGAIN_PENDING_NONE
            && elapsedSince(now, global_pendingLoad.time) >= AGAIN_PENDING_WAIT))
        memset(&global_pendingLoad, 0, sizeof(global_pendingLoad));
    const int pending = global_pendingLoad.phase != AGAIN_PENDING_NONE;
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    return pending;
}

static int newGamePlusLoadAsked(const char* name, PendingLoad* asked) {
    memset(asked, 0, sizeof(*asked));
    AcquireSRWLockShared(&global_newGamePlusLock);
    if (global_pendingLoad.phase == AGAIN_PENDING_ASKED
        && strcmp(global_pendingLoad.folder, name) == 0)
        *asked = global_pendingLoad;
    ReleaseSRWLockShared(&global_newGamePlusLock);
    return asked->phase != AGAIN_PENDING_NONE;
}

static void newGamePlusLoadPutOff(const PendingLoad* asked) {
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    if (global_pendingLoad.phase == AGAIN_PENDING_ASKED && global_pendingLoad.time == asked->time
        && strcmp(global_pendingLoad.folder, asked->folder) == 0)
        memset(&global_pendingLoad, 0, sizeof(global_pendingLoad));
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
}

static void newGamePlusLoadUnstarted(const PendingLoad* asked, LineList* lines) {
    if (asked->phase != AGAIN_PENDING_NONE)
        addLine(lines, "the game's load of %s for New Game Plus of %s did not start, since the "
                "game found no save number for its folder", asked->saveName,
                storyNameOf(asked->story));
}

static void newGamePlusPageOpened(void) {
    if (!global_newGamePlusPlaced) return;
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    const PendingLoad lost = global_pendingLoad;
    memset(&global_pendingLoad, 0, sizeof(global_pendingLoad));
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    if (lost.phase == AGAIN_PENDING_LOADED)
        writeLog("New Game Plus of %s did not start after the load of %s, since the game did "
                 "not go on from the load as the mod expected", storyNameOf(lost.story),
                 lost.saveName);
    else if (lost.phase >= AGAIN_PENDING_STARTED)
        writeLog("the game's load of %s for New Game Plus of %s did not succeed", lost.saveName,
                 storyNameOf(lost.story));
}

static int noStatePending(uint64_t root) {
    uint64_t machine = 0, pending = 1;
    return readQword(root + global_newGamePlusLayout->stateMachine, &machine) && machine
        && readQword(machine + AGAIN_STATE_PENDING, &pending) && !pending;
}

static int newGamePlusStarting(uint64_t root, int chosen) {
    const NewGamePlusLayout* layout = global_newGamePlusLayout;
    unsigned mode = 0, chapter = 0;
    return readDword(root + layout->rootMode, &mode) && (chosen ? (int)mode >= 1 : mode != 0)
        && readDword(root + layout->rootChapter, &chapter) && (int)chapter < 0;
}

static uint64_t gameInfoNow(void) {
    uint64_t info = 0;
    return readQword(global_gameInfoAt, &info) ? info : 0;
}

static int readChoices(uint64_t info, ChoiceCopy* out) {
    const NewGamePlusLayout* layout = global_newGamePlusLayout;
    memset(out, 0, sizeof(*out));
    if (!info || !readDword(info + layout->choiceDifficulty, &out->difficulty)) return 0;
    for (int k = 0; k < AGAIN_CHOICE_PARTS; ++k)
        if (!readDword(info + layout->choiceParts + 4u * (unsigned)k, &out->part[k])) return 0;
    out->held = 1;
    return 1;
}

static int writeChoices(uint64_t info, const ChoiceCopy* choices) {
    const NewGamePlusLayout* layout = global_newGamePlusLayout;
    if (!info || !choices->held || !writeDword(info + layout->choiceDifficulty, choices->difficulty))
        return 0;
    for (int k = 0; k < AGAIN_CHOICE_PARTS; ++k)
        if (!writeDword(info + layout->choiceParts + 4u * (unsigned)k, choices->part[k])) return 0;
    return 1;
}

static void choicesLost(int story, const char* step) {
    if (!InterlockedExchange(&global_choicesLined, 1))
        writeLog("the difficulty chosen on the New Game Plus pages could not be %s, so New Game "
                 "Plus of %s may start on the difficulty of the save the mod loads", step,
                 storyNameOf(story));
}

static int newGamePlusListStory(void) {
    AcquireSRWLockShared(&global_newGamePlusLock);
    const int story = global_selectMark.present ? global_selectMark.offer.story : AGAIN_NOT_HANDLED;
    ReleaseSRWLockShared(&global_newGamePlusLock);
    return story;
}

static int newGamePlusListAnySave(void) {
    AcquireSRWLockShared(&global_newGamePlusLock);
    const int anySave = global_selectMark.present && global_selectMark.offer.anySave;
    ReleaseSRWLockShared(&global_newGamePlusLock);
    return anySave;
}

static int storyStill(int story, unsigned* value, char* why, size_t room) {
    if (readDword(global_saveStoryNowAt, value) && newGamePlusStoryOf(*value) == story) return 1;
    formatInto(why, room, "the story was no longer %s", storyNameOf(story));
    return 0;
}

static int loadDirectoryPrefix(uint64_t root, unsigned char* prefix);

static int loadReady(uint64_t root, char* why, size_t room) {
    unsigned char debugFolders = 1, prefix = 1;
    unsigned status = 0;
    SaveSnapshot snapshot;
    const char* refusal = nullptr;
    const int waiting = atMainMenu(root) && rootIdle(root);
    const int pending = pendingLoadNow(waiting);
    if (!global_savesOn || global_savesEnding || global_savesEnded || !global_pathsKnown
        || !readByte(global_debugFoldersAt, &debugFolders) || debugFolders)
        refusal = "the mod's saves were off";
    else if (pending)
        refusal = "a load for New Game Plus was already under way";
    else if (!waiting)
        refusal = "the game was not waiting at the main menu";
    else if (!readDword(global_dialogStatusAt, &status) || status == AGAIN_DIALOG_SHOWN
             || status == AGAIN_DIALOG_RUNNING)
        refusal = "the game's save dialog was open";
    else if (selectPage(modeNow()) && !conversionUnderWay(modeNow(), nullptr))
        refusal = "an encounter or cinematic select was under way";
    else if (global_game == AGAIN_GAME_PART_TWO
             && (!loadDirectoryPrefix(root, &prefix) || prefix))
        refusal = "the game's list of saves for a load was not the PC's own";
    else if (!readSaveSnapshot(&snapshot) || !snapshot.worker || !savesIdle(&snapshot))
        refusal = "the game was busy saving or loading";
    if (!refusal) return 1;
    formatInto(why, room, "%s", refusal);
    return 0;
}

static int heldNewest(const StoryOffer* offer, const CompletedSave* source) {
    if (!offer->heldValid) return 0;
    if (source->present && strcmp(offer->heldFolder, source->folder) == 0) return 1;
    for (int c = 0; c < AGAIN_CANDIDATES; ++c)
        if (offer->candidate[c].present
            && strcmp(offer->heldFolder, offer->candidate[c].folder) == 0)
            return 1;
    return 0;
}

static int workOutOffer(uint64_t root, int story, int gameShows, BoxOffer* offer, char* why,
                        size_t room) {
    memset(offer, 0, sizeof(*offer));
    const int anySave = anySaveOn();
    offer->anySave = anySave;
    StoryOffer copy;
    AcquireSRWLockShared(&global_newGamePlusLock);
    copy = global_storyOffer[story];
    ReleaseSRWLockShared(&global_newGamePlusLock);
    const CompletedSave* source = offerSourceOf(&copy, anySave);
    OfferFacts facts = {};
    facts.remembered = source->present;
    facts.kept = copy.kept.present && keptUsable(story, &copy.kept);
    facts.held = gameShows && heldNewest(&copy, source)
              && (!anySave
                  || completedKnown(copy.heldFolder, suffixOfFolder(copy.heldFolder, story), 0));
    facts.ready = 1;
    if (offerOf(&facts) == AGAIN_OFFER_GAME) return AGAIN_OFFER_GAME;
    facts.holds = facts.remembered && rememberedHolds(story, source);
    CompletedSave newest;
    memset(&newest, 0, sizeof(newest));
    if (!facts.holds) facts.newest = newestCompletedSave(story, anySave, &newest);
    facts.completedOnDisk = !facts.holds && !facts.newest && facts.kept
                         && completedSaveOnDisk(story, anySave);
    if (offerOf(&facts) == AGAIN_OFFER_GAME) {
        if (!gameShows)
            formatInto(why, room, "the game's saves of %s still held %s", storyNameOf(story),
                       anySave ? "a save the mod could not read"
                               : "a completed save, or one the mod could not read");
        return AGAIN_OFFER_GAME;
    }
    facts.ready = loadReady(root, why, room);
    int number = AGAIN_NO_SLOT;
    int lasting = AGAIN_WHY_FOUND;
    if (facts.ready && (facts.holds || facts.newest)) {
        const CompletedSave* loaded = facts.holds ? source : &newest;
        int save = 0;
        if (classifyName(loaded->folder, story, &save) == AGAIN_NAME_EXTRA)
            lasting = lastingBlock();
        facts.carriable = lasting == AGAIN_WHY_FOUND;
    } else if (facts.ready && facts.kept) {
        NumberFacts numbers;
        if (gatherNumberFacts(story, &numbers))
            number = freeNumberOf(&numbers, backupExpectedNow());
        facts.freeNumber = number != AGAIN_NO_SLOT;
        if (facts.freeNumber && number >= AGAIN_NUMBERED) lasting = lastingBlock();
        facts.carriable = facts.freeNumber && lasting == AGAIN_WHY_FOUND;
    }
    const int kind = offerOf(&facts);
    offer->kind = kind;
    offer->story = story;
    offer->root = root;
    offer->number = number;
    offer->buttons = AGAIN_BOX_BUTTONS;
    if (kind == AGAIN_OFFER_LOAD) {
        offer->save = *source;
    } else if (kind == AGAIN_OFFER_NEWEST) {
        offer->save = newest;
    } else if (kind == AGAIN_OFFER_RESTORE) {
        if (number < AGAIN_NUMBERED) slotNameOf(story, number, offer->save.folder);
        else extraNameOf(story, number, offer->save.folder);
        restoredSaveName(copy.kept.saveName, displayNumberOf(number), story, global_game,
                         offer->save.saveName, sizeof(offer->save.saveName));
    } else if (kind == AGAIN_OFFER_NONE && facts.ready) {
        if (!facts.holds && !facts.newest && !facts.kept)
            formatInto(why, room, "the %s remembered, %s, is no longer in its folder and the "
                       "mod has no copy of it", anySave ? "save" : "completed save",
                       source->saveName);
        else if (!facts.holds && !facts.newest && !facts.freeNumber)
            formatInto(why, room, "no save number was free for the mod's copy of %s",
                       copy.kept.saveName);
        else
            formatInto(why, room, "%s, so %s could not be loaded", lendWhyWords[lasting],
                       facts.holds ? source->saveName
                                   : facts.newest ? newest.saveName : copy.kept.saveName);
    }
    if ((kind == AGAIN_OFFER_LOAD || kind == AGAIN_OFFER_NEWEST) && global_selectSavePlaced
        && !global_rowsOff
        && completedSaveCount(story, AGAIN_SELECT_SAVE_LEAST, anySave)
               >= AGAIN_SELECT_SAVE_LEAST)
        offer->buttons = AGAIN_BOX_BUTTONS_MOST;
    return kind;
}

static void newGamePlusAnswered(int answer, void* context);

static int showOffer(BoxOffer* offer) {
    const MessageBoxShower shower = (MessageBoxShower)(uintptr_t)
        InterlockedCompareExchange64(&global_messageBoxShower, 0, 0);
    char question[AGAIN_LINE_BYTES];
    if (!shower || !offer->save.saveName[0]
        || !formatInto(question, sizeof(question), "New Game Plus starts from %s. Load it now?",
                       offer->save.saveName))
        return 0;
    const int three = offer->buttons == AGAIN_BOX_BUTTONS_MOST;
    const LONG generation = InterlockedIncrement(&global_boxGeneration);
    offer->generation = generation;
    offer->present = 1;
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    global_boxOffer = *offer;
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    int shown = 0;
    AGAIN_TRY {
        shown = shower(newGamePlusTitle[offer->story], question,
                       three ? AGAIN_BOX_BUTTONS_MOST : AGAIN_BOX_BUTTONS,
                       three ? selectSaveButtonWords : newGamePlusButtonWords, AGAIN_BOX_YES,
                       newGamePlusAnswered, (void*)(intptr_t)generation);
    }
    AGAIN_EXCEPT { shown = 0; }
    if (shown == 1) return 1;
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    if (global_boxOffer.generation == generation) global_boxOffer.present = 0;
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    return 0;
}

static int offerShown(BoxOffer* offer, const ChoiceCopy* choices, char* why, size_t room) {
    if (choices) offer->choices = *choices;
    const int shown = showOffer(offer);
    if (!shown && !messageBoxShowerFound())
        formatInto(why, room, "the Mod Menu Framework's ModMenuShowMessageBox was not found");
    else if (!shown)
        formatInto(why, room, "the Mod Menu Framework did not show its box (its log says why)");
    return shown;
}

static int newGamePlusHeld(uint64_t root, int story, int atStart, const ChoiceCopy* choices) {
    const int gameShows = gameOffersNewGamePlus(root);
    BoxOffer offer;
    char why[AGAIN_LINE_BYTES];
    why[0] = 0;
    const int kind = workOutOffer(root, story, gameShows, &offer, why, sizeof(why));
    int shown = 0;
    if (kind == AGAIN_OFFER_LOAD || kind == AGAIN_OFFER_NEWEST || kind == AGAIN_OFFER_RESTORE) {
        if (!atStart) return 0;
        shown = offerShown(&offer, choices, why, sizeof(why));
    } else if (kind == AGAIN_OFFER_GAME && !gameShows && !why[0]) {
        formatInto(why, sizeof(why), "no %s of %s was left to start from",
                   offer.anySave ? "save" : "completed save", storyNameOf(story));
    }
    const int held = pressHeld(shown, gameShows);
    if (!shown && why[0] && (atStart || held))
        writeLog("New Game Plus of %s %s, since %s", storyNameOf(story),
                 held ? "did nothing" : "went on from the save the game holds", why);
    return held;
}

static int selectStartNow(uint64_t root, const NewGamePlusLayout* layout) {
    unsigned chapter = 0;
    if (!readDword(root + layout->rootChapter, &chapter) || (int)chapter < 0) return 0;
    const unsigned area = modeNow();
    return area == AGAIN_MODE_CHAPTERS || (selectPage(area) && conversionUnderWay(area, nullptr));
}

static int selectStartOf(uint64_t root, SelectStart* out) {
    memset(out, 0, sizeof(*out));
    const unsigned choice = (unsigned)global_startChoice;
    unsigned chapter = 0;
    if (!global_startSelect || choice < choiceOff || choice > choiceFullLoadout
        || !readDword(root + global_newGamePlusLayout->rootChapter, &chapter)
        || (int)chapter < 0)
        return 0;
    const unsigned area = modeNow();
    if (selectPage(area)) {
        Conversion held;
        if (!conversionUnderWay(area, &held)) return 0;
        out->converted = 1;
        out->entry = held.entry;
        out->task = held.task;
    } else if (area != AGAIN_MODE_CHAPTERS) {
        return 0;
    }
    out->present = 1;
    out->choice = choice;
    out->areaMode = area;
    out->chapter = (int)chapter;
    return 1;
}

static void selectStartWords(const SelectStart* select, char* out, size_t room) {
    if (!select->converted)
        formatInto(out, room, "the Chapter Select start of chapter %d", select->chapter + 1);
    else
        formatInto(out, room, "the %s chosen",
                   select->areaMode == AGAIN_MODE_ENCOUNTERS ? "encounter" : "cinematic");
}

static int selectHeldOffered(int story) {
    const int anySave = anySaveOn();
    StoryOffer copy;
    AcquireSRWLockShared(&global_newGamePlusLock);
    copy = global_storyOffer[story];
    ReleaseSRWLockShared(&global_newGamePlusLock);
    const CompletedSave* source = offerSourceOf(&copy, anySave);
    return copy.heldValid && source->present && strcmp(copy.heldFolder, source->folder) == 0
        && (!anySave
            || completedKnown(copy.heldFolder, suffixOfFolder(copy.heldFolder, story), 0))
        && rememberedHolds(story, source);
}

static int selectStartHeld(uint64_t root, int story, const ChoiceCopy* choices) {
    if (selectHeldOffered(story)) return 0;
    char what[96], why[AGAIN_LINE_BYTES];
    selectStartWords(&choices->select, what, sizeof(what));
    why[0] = 0;
    BoxOffer offer;
    const int kind = workOutOffer(root, story, 0, &offer, why, sizeof(why));
    int shown = 0;
    if (kind == AGAIN_OFFER_LOAD || kind == AGAIN_OFFER_NEWEST || kind == AGAIN_OFFER_RESTORE) {
        shown = offerShown(&offer, choices, why, sizeof(why));
    } else if (!why[0]) {
        formatInto(why, sizeof(why), "the mod knows no %s of %s to start it from",
                   offer.anySave ? "save" : "completed save", storyNameOf(story));
    }
    if (!shown)
        writeLog("%s did nothing, so New Game Plus did not start, since %s", what, why);
    return 1;
}

static void pressingNewGamePlus(void* registers) {
    const NewGamePlusLayout* layout = global_newGamePlusLayout;
    if (loaderHookRegister(registers, layout->idRegister) != global_newGamePlusId) return;
    startChoiceDropped();
    const int story = newGamePlusStoryNow();
    if (story == AGAIN_NOT_HANDLED) return;
    const uint64_t root = loaderHookRegister(registers, layout->rootRegister);
    if (newGamePlusHeld(root, story, 0, nullptr))
        loaderHookSetRegister(registers, layout->idRegister, 0);
}

static void newGamePlusPressed(void* registers, void*) {
    if (!global_newGamePlusPlaced) return;
    AGAIN_TRY { pressingNewGamePlus(registers); }
    AGAIN_EXCEPT {
        faultLine(&global_newGamePlusPressFaulted, "work at the New Game Plus button's press");
    }
}

static void rowChoiceTaken(uint64_t root);

static void steppingNewGame(void* registers) {
    const NewGamePlusLayout* layout = global_newGamePlusLayout;
    if (global_stepPassing) return;
    const uint32_t step = (uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RDX);
    const uint64_t root = loaderHookRegister(registers, LOADER_REGISTER_RCX);
    if (step == AGAIN_START_STEP && global_game == AGAIN_GAME_PART_ONE) {
        rowChoiceTaken(root);
        return;
    }
    if (step != layout->lastStep) return;
    const int story = newGamePlusStoryNow();
    if (story == AGAIN_NOT_HANDLED) return;
    SelectStart select;
    if (selectStartOf(root, &select)) {
        if (select.choice == choiceOff) return;
        int held = newGamePlusListStory() != AGAIN_NOT_HANDLED
                || pendingLoadNow(atMainMenu(root) && rootIdle(root));
        if (!held) {
            ChoiceCopy choices;
            readChoices(gameInfoNow(), &choices);
            choices.select = select;
            held = selectStartHeld(root, story, &choices);
        }
        if (held) loaderHookSetRegister(registers, LOADER_REGISTER_RDX, AGAIN_STEP_HELD);
        return;
    }
    if (!newGamePlusStarting(root, 0) || selectPage(modeNow())) return;
    int held = newGamePlusListStory() != AGAIN_NOT_HANDLED
            || pendingLoadNow(atMainMenu(root) && rootIdle(root));
    if (!held) {
        ChoiceCopy choices;
        readChoices(gameInfoNow(), &choices);
        held = newGamePlusHeld(root, story, 1, &choices);
    }
    if (held) loaderHookSetRegister(registers, LOADER_REGISTER_RDX, AGAIN_STEP_HELD);
}

static int holdFaultedStep(void* registers) {
    const NewGamePlusLayout* layout = global_newGamePlusLayout;
    if (global_stepPassing
        || (uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RDX) != layout->lastStep)
        return 0;
    const uint64_t root = loaderHookRegister(registers, LOADER_REGISTER_RCX);
    if (newGamePlusStoryNow() == AGAIN_NOT_HANDLED) return 0;
    SelectStart select;
    if (selectStartOf(root, &select)) {
        if (select.choice == choiceOff) return 0;
        loaderHookSetRegister(registers, LOADER_REGISTER_RDX, AGAIN_STEP_HELD);
        char what[96];
        selectStartWords(&select, what, sizeof(what));
        writeLog("%s did nothing, so New Game Plus did not start, since the mod's work at the "
                 "last step faulted", what);
        return 1;
    }
    if (!newGamePlusStarting(root, 0) || selectPage(modeNow())) return 0;
    int offered = 0;
    AGAIN_TRY { offered = gameOffersNewGamePlus(root); }
    AGAIN_EXCEPT { offered = 0; }
    if (!offered) loaderHookSetRegister(registers, LOADER_REGISTER_RDX, AGAIN_STEP_HELD);
    return 0;
}

static void newGameStepped(void* registers, void*) {
    if (!global_newGamePlusPlaced) return;
    AGAIN_TRY { steppingNewGame(registers); }
    AGAIN_EXCEPT {
        if (!holdFaultedStep(registers) && !InterlockedExchange(&global_stepFaulted, 1))
            writeLog("the mod's work at the new game's last step faulted; a New Game Plus start "
                     "goes on there only where the game itself offers New Game Plus");
    }
}

static int loadDirectoryPrefix(uint64_t root, unsigned char* prefix) {
    unsigned index = 0;
    if (!readDword(root + AGAIN_PART_TWO_ROOT_DIRECTORY_INDEX, &index)) return 0;
    const uint64_t directory = root + AGAIN_PART_TWO_ROOT_DIRECTORIES
        + (uint64_t)((int64_t)(int32_t)index * (int64_t)global_saveLayout->directoryBytes);
    return readByte(directory, prefix);
}

static int writeLoadName(uint64_t at, const char* folder) {
    uint64_t words[AGAIN_ROOT_NAME_BYTES / 8] = {};
    const size_t length = strlen(folder);
    if (!length || length >= AGAIN_ROOT_NAME_BYTES) return 0;
    memcpy(words, folder, length);
    for (int i = 0; i < AGAIN_ROOT_NAME_BYTES / 8; ++i)
        if (!writeQword(at + 8ull * (unsigned)i, words[i])) return 0;
    return 1;
}

static int autosavePlanOf(int story, const char* folder, unsigned storyValue, int* number,
                          char* why, size_t room) {
    const NewGamePlusLayout* layout = global_newGamePlusLayout;
    *number = AGAIN_NO_SLOT;
    int loaded = 0;
    const int loadedKind = folder ? classifyName(folder, story, &loaded) : AGAIN_NAME_NONE;
    if (loadedKind == AGAIN_NAME_AUTOSAVE) return AGAIN_AUTOSAVE_AT_ONCE;
    char autosave[AGAIN_NAME_BYTES];
    slotNameOf(story, AGAIN_AUTOSAVE_ENTRY, autosave);
    const int staged = stagedPresent(global_gameSuffix[story][AGAIN_AUTOSAVE_ENTRY]);
    if (!staged && !folderPresent(autosave)) return AGAIN_AUTOSAVE_AT_ONCE;
    unsigned autosaveSlot = AGAIN_NO_AUTOSAVE_SLOT, backedUp = 0;
    if (!readDword(global_saveManager + global_saveLayout->managerAutosaveSlot, &autosaveSlot)
        || !readDword(global_saveManager + layout->backedUpMask, &backedUp)) {
        formatInto(why, room, "the game's record of its autosave could not be read");
        return AGAIN_AUTOSAVE_UNREAD;
    }
    const unsigned bit = storyValue & 31u;
    if ((backedUp >> bit) & 1u) return AGAIN_AUTOSAVE_AT_ONCE;
    if (autosaveSlot != AGAIN_NO_AUTOSAVE_SLOT) {
        char backupRoom = 0;
        AGAIN_TRY {
            backupRoom = ((BackupRoomTest)(uintptr_t)global_backupRoomTest)(global_saveManager,
                                                                           1u << bit, 1);
        }
        AGAIN_EXCEPT { backupRoom = 0; }
        if (backupRoom) return AGAIN_AUTOSAVE_GAME;
    }
    NumberFacts numbers;
    if (!staged && gatherNumberFacts(story, &numbers)) {
        *number = freeNumberOf(&numbers, !folder || loadedKind == AGAIN_NAME_EXTRA);
        if (*number != AGAIN_NO_SLOT) return AGAIN_AUTOSAVE_COPY;
    }
    return AGAIN_AUTOSAVE_QUESTION;
}

static int copyAutosave(int story, int number, char* why, size_t room) {
    char autosave[AGAIN_NAME_BYTES], target[AGAIN_NAME_BYTES], text[256];
    char before[AGAIN_WRITTEN_BYTES], after[AGAIN_WRITTEN_BYTES], copied[AGAIN_WRITTEN_BYTES];
    wchar_t from[AGAIN_PATH_CHARACTERS], to[AGAIN_PATH_CHARACTERS];
    ULONGLONG beforeSize = 0, afterSize = 0, copiedSize = 0;
    slotNameOf(story, AGAIN_AUTOSAVE_ENTRY, autosave);
    if (number < AGAIN_NUMBERED) slotNameOf(story, number, target);
    else extraNameOf(story, number, target);
    if (!savePathOf(global_savedataPath, autosave, nullptr, from)
        || !savePathOf(global_savedataPath, target, nullptr, to)) {
        formatInto(why, room, "the folders' paths could not be made");
        return 0;
    }
    if (!saveFileFacts(from, before, &beforeSize)) {
        formatInto(why, room, "the autosave's files could not be read");
        return 0;
    }
    if (!CreateDirectoryW(to, nullptr)) {
        windowsErrorText(GetLastError(), text, sizeof(text));
        formatInto(why, room, "Save Game %d's folder could not be made for a copy of the autosave "
                   "(%s)", displayNumberOf(number), text);
        return 0;
    }
    DWORD error = 0;
    if (!copyFolderFiles(from, to, paramsFileName, &error)
        || !saveFileFacts(from, after, &afterSize) || afterSize != beforeSize
        || strcmp(after, before) != 0
        || !saveFileFacts(to, copied, &copiedSize) || copiedSize != beforeSize
        || strcmp(copied, before) != 0) {
        removeFolderFiles(to);
        if (error) windowsErrorText(error, text, sizeof(text));
        else formatInto(text, sizeof(text), "the copy did not match the autosave");
        formatInto(why, room, "the autosave could not be copied into Save Game %d's folder (%s)",
                   displayNumberOf(number), text);
        return 0;
    }
    return 1;
}

static int startGameLoad(uint64_t root, const char* folder, int plan, char* why, size_t room) {
    const SaveLayout* save = global_saveLayout;
    unsigned char prefix = 1;
    if (global_game == AGAIN_GAME_PART_TWO && (!loadDirectoryPrefix(root, &prefix) || prefix)) {
        formatInto(why, room, "the game's list of saves for a load was not the PC's own");
        return 0;
    }
    const int backup = plan == AGAIN_AUTOSAVE_GAME;
    if (folder
        && (!writeLoadName(root + save->rootName[0], folder)
            || !writeDword(root + save->rootKind + AGAIN_ROOT_PURPOSE,
                           backup ? AGAIN_PURPOSE_BACKUP_FIRST : AGAIN_PURPOSE_NO_BACKUP))) {
        formatInto(why, room, "the game's load could not be set up");
        return 0;
    }
    char queued = 0;
    AGAIN_TRY {
        if (backup)
            queued = ((RootKindChange)(uintptr_t)global_savingChange)(
                root, AGAIN_KIND_BACKUP_THEN_LOAD);
        else
            queued = ((RootStateChange)(uintptr_t)global_loadingChange)(root);
    }
    AGAIN_EXCEPT { queued = 0; }
    if (queued) return 1;
    formatInto(why, room, "the game did not take the step to its load");
    return 0;
}

static int deferredLoadPossible(void) {
    return global_newGamePlusPlaced
        && (global_game != AGAIN_GAME_PART_TWO || global_rootGameGetter);
}

#define AGAIN_DEFERRED_GONE    0
#define AGAIN_DEFERRED_WAITING 1
#define AGAIN_DEFERRED_ENDED   2
#define AGAIN_DEFERRED_LENT    3

static int rootGameStill(uint64_t root) {
    uint64_t now = 0;
    if (global_game == AGAIN_GAME_PART_TWO) {
        if (global_rootGameGetter) {
            AGAIN_TRY { now = ((RootGameGetter)(uintptr_t)global_rootGameGetter)(); }
            AGAIN_EXCEPT { now = 0; }
        }
    } else {
        AcquireSRWLockShared(&global_lendLock);
        now = global_rootGame;
        ReleaseSRWLockShared(&global_lendLock);
    }
    return now && now == root;
}

static int deferredLoadTaken(const DeferredLoad* held) {
    AcquireSRWLockExclusive(&global_lendLock);
    const int ours = global_deferredLoad.present
                  && global_deferredLoad.madeTime == held->madeTime;
    if (ours) memset(&global_deferredLoad, 0, sizeof(global_deferredLoad));
    ReleaseSRWLockExclusive(&global_lendLock);
    return ours;
}

static int deferredLendTried(const DeferredLoad* held, uint64_t key, int late, LineList* lines,
                             LendWhy* cause) {
    int outcome = AGAIN_DEFERRED_GONE;
    for (int attempt = 0; attempt < 2; ++attempt) {
        SlotFacts facts;
        const int gathered = !publishedLendTo(held->story, held->save);
        if (gathered) gatherSlotFacts(held->story, held->save, &facts);
        int again = 0;
        memset(cause, 0, sizeof(*cause));
        AcquireSRWLockExclusive(&global_lendLock);
        AGAIN_TRY {
            DeferredLoad* later = &global_deferredLoad;
            if (later->present && later->madeTime == held->madeTime) {
                const int slot = lendLocked(held->story, held->save, AGAIN_PURPOSE_LOAD, key,
                                            AGAIN_FROM_FRAME, 1, AGAIN_NO_SLOT,
                                            gathered ? &facts : nullptr, &again, lines, cause);
                if (again && attempt) {
                    again = 0;
                    cause->reason = AGAIN_WHY_LEND_LOST;
                }
                if (!again) {
                    outcome = slot >= 0 ? AGAIN_DEFERRED_LENT
                            : slot == AGAIN_NO_SLOT && !late ? AGAIN_DEFERRED_WAITING
                            : AGAIN_DEFERRED_ENDED;
                    if (outcome == AGAIN_DEFERRED_WAITING) later->why = *cause;
                    else memset(later, 0, sizeof(*later));
                }
            } else {
                outcome = AGAIN_DEFERRED_GONE;
            }
        }
        AGAIN_EXCEPT {
            again = 0;
            cause->reason = AGAIN_WHY_MANAGER_UNREAD;
            outcome = AGAIN_DEFERRED_GONE;
            if (global_deferredLoad.present && global_deferredLoad.madeTime == held->madeTime) {
                memset(&global_deferredLoad, 0, sizeof(global_deferredLoad));
                outcome = AGAIN_DEFERRED_ENDED;
            }
        }
        ReleaseSRWLockExclusive(&global_lendLock);
        if (!again) break;
    }
    return outcome;
}

static void deferredClaimClosed(int story, int save, uint64_t key) {
    AcquireSRWLockExclusive(&global_lendLock);
    AGAIN_TRY {
        LendRecord* lend = lendTo(story, save);
        if (lend && lend->claim.open && lend->claim.key == key) {
            beginLendChange();
            lend->claim.open = 0;
            endLendChange();
        }
    }
    AGAIN_EXCEPT {}
    ReleaseSRWLockExclusive(&global_lendLock);
}

static int deferredLoadStarted(const DeferredLoad* held, char* why, size_t room) {
    const PendingLoad* asked = &held->asked;
    if (asked->phase != AGAIN_PENDING_NONE) {
        AcquireSRWLockExclusive(&global_newGamePlusLock);
        const int noted = global_pendingLoad.phase == AGAIN_PENDING_NONE;
        if (noted) {
            global_pendingLoad = *asked;
            global_pendingLoad.time = GetTickCount64();
        }
        ReleaseSRWLockExclusive(&global_newGamePlusLock);
        if (!noted) {
            formatInto(why, room, "a load for New Game Plus was already under way");
            return 0;
        }
    }
    if (startGameLoad(held->root, held->name, AGAIN_AUTOSAVE_AT_ONCE, why, room)) return 1;
    if (asked->phase != AGAIN_PENDING_NONE) {
        AcquireSRWLockExclusive(&global_newGamePlusLock);
        if (global_pendingLoad.phase == AGAIN_PENDING_ASKED
            && strcmp(global_pendingLoad.folder, asked->folder) == 0)
            memset(&global_pendingLoad, 0, sizeof(global_pendingLoad));
        ReleaseSRWLockExclusive(&global_newGamePlusLock);
    }
    return 0;
}

static void deferredLoadTick(ULONGLONG now) {
    DeferredLoad held;
    int lent = 0;
    AcquireSRWLockExclusive(&global_lendLock);
    held = global_deferredLoad;
    if (held.present && !held.save) lent = lendAt(held.story, held.slot) != nullptr;
    ReleaseSRWLockExclusive(&global_lendLock);
    if (!held.present) return;
    const int number = held.save ? held.save : held.slot + 1;
    char why[AGAIN_LINE_BYTES];
    why[0] = 0;
    char lineText[AGAIN_LINES_MOST][AGAIN_LINE_BYTES];
    LineList lines = { 0, AGAIN_LINES_MOST, lineText };
    const int late = elapsedSince(now, held.madeTime) >= AGAIN_LONG_WAIT;
    if (!rootGameStill(held.root)) {
        if (deferredLoadTaken(&held)) {
            addLine(&lines, "Save Game %d of %s was not loaded after it was put off, since the "
                    "game's RootGame had been replaced", number, storyNameOf(held.story));
            newGamePlusLoadUnstarted(&held.asked, &lines);
            writeLines(&lines);
        }
        return;
    }
    unsigned storyValue = 0;
    const int sameStory = readDword(global_saveStoryNowAt, &storyValue)
                       && storyIndexOf((int)storyValue) == held.story;
    if (!sameStory)
        formatInto(why, sizeof(why), "the story was no longer %s", storyNameOf(held.story));
    const int ready = !lent && sameStory && loadReady(held.root, why, sizeof(why));
    if (!ready && !late) return;
    if (held.save && ready) {
        const uint64_t key = currentKey();
        LendWhy cause;
        const int outcome = deferredLendTried(&held, key, late, &lines, &cause);
        if (outcome == AGAIN_DEFERRED_LENT) {
            if (deferredLoadStarted(&held, why, sizeof(why))) {
                writeLines(&lines);
                return;
            }
            deferredClaimClosed(held.story, held.save, key);
            addLine(&lines, "Save Game %d of %s was not loaded after a number could carry it, "
                    "since %s", number, storyNameOf(held.story), why);
        } else if (outcome == AGAIN_DEFERRED_ENDED) {
            char words[AGAIN_LINE_BYTES];
            whyWords(&cause, words, sizeof(words));
            if (late && cause.reason != AGAIN_WHY_TABLE_CHANGED)
                addLine(&lines, "Save Game %d of %s was not loaded, since %s, and no number could "
                        "carry it within ten seconds", number, storyNameOf(held.story), words);
            else
                addLine(&lines, "Save Game %d of %s was not loaded after it was put off, since %s",
                        number, storyNameOf(held.story), words);
        }
        if (outcome == AGAIN_DEFERRED_LENT || outcome == AGAIN_DEFERRED_ENDED)
            newGamePlusLoadUnstarted(&held.asked, &lines);
        writeLines(&lines);
        return;
    }
    if (!deferredLoadTaken(&held)) return;
    if (ready) {
        if (deferredLoadStarted(&held, why, sizeof(why))) return;
        addLine(&lines, "Save Game %d of %s was not loaded after its number was free again, "
                "since %s", held.slot + 1, storyNameOf(held.story), why);
    } else if (held.save) {
        addLine(&lines, "Save Game %d of %s was not loaded after it was put off, since %s", number,
                storyNameOf(held.story), why);
    } else if (lent) {
        addLine(&lines, "Save Game %d of %s was not loaded, since its number was carrying Save "
                "Game %d, %s, and it was still not done ten seconds later", held.slot + 1,
                storyNameOf(held.story), held.carried, carriedWorkOf(held.purpose));
    } else {
        addLine(&lines, "Save Game %d of %s was not loaded after its number was free again, "
                "since %s", held.slot + 1, storyNameOf(held.story), why);
    }
    newGamePlusLoadUnstarted(&held.asked, &lines);
    writeLines(&lines);
}

static int restoreCompletedSave(BoxOffer* offer, char* why, size_t room) {
    const int story = offer->story;
    StoryOffer copy;
    AcquireSRWLockShared(&global_newGamePlusLock);
    copy = global_storyOffer[story];
    ReleaseSRWLockShared(&global_newGamePlusLock);
    NumberFacts numbers;
    const int number = offer->number;
    if (!copy.kept.present || !keptUsable(story, &copy.kept)) {
        formatInto(why, room, "the mod's copy of the completed save could no longer be read");
        return 0;
    }
    if (completedSaveOnDisk(story, offer->anySave)) {
        formatInto(why, room, "the game's saves of %s held %s again, or one the mod could not "
                   "read", storyNameOf(story), offer->anySave ? "a save" : "a completed save");
        return 0;
    }
    if (!gatherNumberFacts(story, &numbers)
        || !(number < AGAIN_NUMBERED ? numbers.numberedFree[number]
                                     : numbers.extraFree == number)) {
        formatInto(why, room, "Save Game %d was no longer free", displayNumberOf(number));
        return 0;
    }
    wchar_t kept[AGAIN_PATH_CHARACTERS], target[AGAIN_PATH_CHARACTERS];
    char text[256];
    if (!modFolderPathOf(keptFolderName[story], kept)
        || !savePathOf(global_savedataPath, offer->save.folder, nullptr, target)) {
        formatInto(why, room, "the folders' paths could not be made");
        return 0;
    }
    if (!CreateDirectoryW(target, nullptr)) {
        windowsErrorText(GetLastError(), text, sizeof(text));
        formatInto(why, room, "Save Game %d's folder could not be made (%s)",
                   displayNumberOf(number), text);
        return 0;
    }
    DWORD error = 0;
    char written[AGAIN_WRITTEN_BYTES];
    ULONGLONG size = 0;
    if (!copyFolderFiles(kept, target, paramsFileName, &error)
        || !saveFileFacts(target, written, &size) || size != copy.kept.size
        || strcmp(written, copy.kept.written) != 0) {
        removeFolderFiles(target);
        if (error) windowsErrorText(error, text, sizeof(text));
        else formatInto(text, sizeof(text), "the copy did not match the mod's");
        formatInto(why, room, "the mod's copy could not be written into Save Game %d's folder (%s)",
                   displayNumberOf(number), text);
        return 0;
    }
    CompletedSave restored = copy.kept;
    formatInto(restored.folder, sizeof(restored.folder), "%s", offer->save.folder);
    formatInto(restored.saveName, sizeof(restored.saveName), "%s", offer->save.saveName);
    restored.present = 1;
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    global_storyOffer[story].remembered = restored;
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    writeOfferFile(story);
    offer->save = restored;
    return 1;
}

static void pendLoad(const BoxOffer* offer) {
    if (!offer->choices.held) choicesLost(offer->story, "kept when START was pressed");
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    PendingLoad* pending = &global_pendingLoad;
    memset(pending, 0, sizeof(*pending));
    pending->phase = AGAIN_PENDING_ASKED;
    pending->story = offer->story;
    pending->slot = AGAIN_NO_SLOT;
    pending->anySave = offer->anySave;
    formatInto(pending->folder, sizeof(pending->folder), "%s", offer->save.folder);
    formatInto(pending->saveName, sizeof(pending->saveName), "%s", offer->save.saveName);
    pending->time = GetTickCount64();
    pending->choices = offer->choices;
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
}

static void overwriteAnswered(int answer, void* context);

static int askOverwrite(const BoxOffer* offer, int kind) {
    const MessageBoxShower shower = (MessageBoxShower)(uintptr_t)
        InterlockedCompareExchange64(&global_messageBoxShower, 0, 0);
    if (!shower) return 0;
    const LONG generation = InterlockedIncrement(&global_boxGeneration);
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    global_overwriteAsk.present = 1;
    global_overwriteAsk.generation = generation;
    global_overwriteAsk.kind = kind;
    global_overwriteAsk.offer = *offer;
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    int shown = 0;
    AGAIN_TRY {
        shown = shower(overwriteTitle, overwriteQuestion, AGAIN_BOX_BUTTONS, overwriteButtonWords,
                       AGAIN_BOX_OK, overwriteAnswered, (void*)(intptr_t)generation);
    }
    AGAIN_EXCEPT { shown = 0; }
    if (shown == 1) return 1;
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    if (global_overwriteAsk.generation == generation) global_overwriteAsk.present = 0;
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    return 0;
}

static void loadChosen(const BoxOffer* offer, unsigned storyValue, int consent) {
    char why[AGAIN_LINE_BYTES];
    why[0] = 0;
    int number = AGAIN_NO_SLOT;
    int plan = autosavePlanOf(offer->story, offer->save.folder, storyValue, &number, why,
                              sizeof(why));
    if (plan == AGAIN_AUTOSAVE_QUESTION && consent) plan = AGAIN_AUTOSAVE_AT_ONCE;
    if (plan == AGAIN_AUTOSAVE_QUESTION) {
        if (askOverwrite(offer, AGAIN_ASK_LOAD)) return;
        formatInto(why, sizeof(why), "no save number was free for a copy of the autosave and the "
                   "Mod Menu Framework did not show the question about it");
    }
    int ok = plan != AGAIN_AUTOSAVE_UNREAD && plan != AGAIN_AUTOSAVE_QUESTION;
    if (ok && plan == AGAIN_AUTOSAVE_COPY) ok = copyAutosave(offer->story, number, why, sizeof(why));
    if (ok) ok = startGameLoad(offer->root, offer->save.folder, plan, why, sizeof(why));
    if (!ok) {
        writeLog("the load of %s for New Game Plus of %s did not go ahead, since %s",
                 offer->save.saveName, storyNameOf(offer->story), why);
        return;
    }
    pendLoad(offer);
}

static void loadOffer(const BoxOffer* given) {
    BoxOffer offer = *given;
    char why[AGAIN_LINE_BYTES];
    why[0] = 0;
    unsigned storyValue = 0;
    int ok = storyStill(offer.story, &storyValue, why, sizeof(why))
          && loadReady(offer.root, why, sizeof(why));
    if (ok && offer.kind == AGAIN_OFFER_RESTORE) {
        ok = restoreCompletedSave(&offer, why, sizeof(why));
    } else if (ok && !rememberedHolds(offer.story, &offer.save)) {
        formatInto(why, sizeof(why), "its folder no longer held it");
        ok = 0;
    }
    if (ok) {
        loadChosen(&offer, storyValue, 0);
        return;
    }
    writeLog("the load of %s for New Game Plus of %s did not go ahead, since %s",
             offer.save.saveName, storyNameOf(offer.story), why);
}

static int openSelectList(const BoxOffer* offer, int consent, char* why, size_t room) {
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    memset(&global_selectMark, 0, sizeof(global_selectMark));
    global_selectMark.present = 1;
    global_selectMark.consent = consent;
    global_selectMark.time = GetTickCount64();
    global_selectMark.offer = *offer;
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    char taken = 0;
    AGAIN_TRY {
        taken = ((RootPurposeChange)(uintptr_t)global_selectingChange)(offer->root,
                                                                     AGAIN_PURPOSE_BACKUP_FIRST);
    }
    AGAIN_EXCEPT { taken = 0; }
    if (taken) return 1;
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    memset(&global_selectMark, 0, sizeof(global_selectMark));
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    formatInto(why, room, "the game did not take the step to its save list");
    return 0;
}

static void selectSave(const BoxOffer* offer) {
    char why[AGAIN_LINE_BYTES];
    why[0] = 0;
    unsigned storyValue = 0;
    int number = AGAIN_NO_SLOT, plan = AGAIN_AUTOSAVE_UNREAD;
    int ok = storyStill(offer->story, &storyValue, why, sizeof(why))
          && loadReady(offer->root, why, sizeof(why));
    if (ok) {
        plan = autosavePlanOf(offer->story, nullptr, storyValue, &number, why, sizeof(why));
        ok = plan != AGAIN_AUTOSAVE_UNREAD;
    }
    if (ok && plan == AGAIN_AUTOSAVE_QUESTION) {
        if (askOverwrite(offer, AGAIN_ASK_LIST)) return;
        formatInto(why, sizeof(why), "no save number was free for a copy of the autosave and the "
                   "Mod Menu Framework did not show the question about it");
        ok = 0;
    }
    if (ok) ok = openSelectList(offer, 0, why, sizeof(why));
    if (!ok)
        writeLog("the save list for New Game Plus of %s was not opened, since %s",
                 storyNameOf(offer->story), why);
}

static void overwriteAgreed(const OverwriteAsk* ask) {
    BoxOffer offer = ask->offer;
    char why[AGAIN_LINE_BYTES];
    why[0] = 0;
    unsigned storyValue = 0;
    int ok = storyStill(offer.story, &storyValue, why, sizeof(why))
          && loadReady(offer.root, why, sizeof(why));
    if (ask->kind == AGAIN_ASK_LIST) {
        if (ok) ok = openSelectList(&offer, 1, why, sizeof(why));
        if (!ok)
            writeLog("the save list for New Game Plus of %s was not opened, since %s",
                     storyNameOf(offer.story), why);
        return;
    }
    if (ok && !rememberedHolds(offer.story, &offer.save)) {
        formatInto(why, sizeof(why), "its folder no longer held it");
        ok = 0;
    }
    if (ok) {
        loadChosen(&offer, storyValue, 1);
        return;
    }
    writeLog("the load of %s for New Game Plus of %s did not go ahead, since %s",
             offer.save.saveName, storyNameOf(offer.story), why);
}

static void overwriteAnswered(int answer, void* context) {
    OverwriteAsk ask;
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    ask = global_overwriteAsk;
    const int ours = ask.present && ask.generation == (LONG)(intptr_t)context;
    if (ours) global_overwriteAsk.present = 0;
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    if (!ours || answer != AGAIN_BOX_OK) return;
    AGAIN_TRY { overwriteAgreed(&ask); }
    AGAIN_EXCEPT { faultLine(&global_overwriteFaulted, "work at the question about the autosave"); }
}

static void newGamePlusAnswered(int answer, void* context) {
    BoxOffer offer;
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    offer = global_boxOffer;
    const int ours = offer.present && offer.generation == (LONG)(intptr_t)context;
    if (ours) global_boxOffer.present = 0;
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    if (!ours) return;
    if (answer == AGAIN_BOX_YES) {
        AGAIN_TRY { loadOffer(&offer); }
        AGAIN_EXCEPT { faultLine(&global_answerFaulted, "work at the New Game Plus box's YES"); }
    } else if (answer == AGAIN_BOX_SELECT && offer.buttons == AGAIN_BOX_BUTTONS_MOST) {
        AGAIN_TRY { selectSave(&offer); }
        AGAIN_EXCEPT {
            faultLine(&global_selectFaulted, "work at the New Game Plus box's SELECT SAVE");
        }
    }
}

static int takeSelectMark(uint64_t root, SelectMark* out) {
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    *out = global_selectMark;
    const int ours = out->present && out->offer.root == root;
    if (ours) memset(&global_selectMark, 0, sizeof(global_selectMark));
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    return ours;
}

static void chosenSaveName(int story, const char* folder, char* out, size_t room) {
    wchar_t path[AGAIN_PATH_CHARACTERS];
    int complete = 0, number = 0;
    if (savePathOf(global_savedataPath, folder, nullptr, path)
        && readParamsFile(path, &complete, out, room)) {
        numberedSaveName(story, folder, out, room);
        return;
    }
    const int kind = classifyName(folder, story, &number);
    if (kind == AGAIN_NAME_AUTOSAVE) formatInto(out, room, "the autosave");
    else if (kind == AGAIN_NAME_NUMBERED || kind == AGAIN_NAME_EXTRA)
        formatInto(out, room, "Save Game %d", displayNumberOf(number));
    else formatInto(out, room, "%s", folder);
}

static void slotPicking(void* registers) {
    const uint64_t root = loaderHookRegister(registers,
                                             global_newGamePlusLayout->listRootRegister);
    SelectMark mark;
    if (!takeSelectMark(root, &mark)) return;
    BoxOffer offer = mark.offer;
    char why[AGAIN_LINE_BYTES], name[AGAIN_NAME_BYTES];
    why[0] = 0;
    name[0] = 0;
    memset(&offer.save, 0, sizeof(offer.save));
    formatInto(offer.save.saveName, sizeof(offer.save.saveName), "the save chosen");
    unsigned storyValue = 0;
    int number = 0;
    int ok = storyStill(offer.story, &storyValue, why, sizeof(why));
    if (ok && !readName(root + global_saveLayout->rootName[0], name)) {
        formatInto(why, sizeof(why), "the game's name of the save chosen could not be read");
        ok = 0;
    }
    const int kind = ok ? classifyName(name, offer.story, &number) : AGAIN_NAME_NONE;
    if (ok) {
        formatInto(offer.save.folder, sizeof(offer.save.folder), "%s", name);
        chosenSaveName(offer.story, name, offer.save.saveName, sizeof(offer.save.saveName));
        offer.save.present = 1;
    }
    if (ok && ((kind != AGAIN_NAME_NUMBERED && kind != AGAIN_NAME_AUTOSAVE
                && kind != AGAIN_NAME_EXTRA)
               || !completedKnown(name, suffixOfFolder(name, offer.story), offer.anySave))) {
        formatInto(why, sizeof(why), "the mod could not read it as a %s of %s",
                   offer.anySave ? "save" : "completed save", storyNameOf(offer.story));
        ok = 0;
    }
    int plan = AGAIN_AUTOSAVE_UNREAD, copyNumber = AGAIN_NO_SLOT;
    if (ok) {
        plan = autosavePlanOf(offer.story, name, storyValue, &copyNumber, why, sizeof(why));
        ok = plan != AGAIN_AUTOSAVE_UNREAD;
    }
    if (ok && plan == AGAIN_AUTOSAVE_QUESTION && mark.consent) plan = AGAIN_AUTOSAVE_AT_ONCE;
    if (ok && plan == AGAIN_AUTOSAVE_QUESTION) {
        pendLoad(&offer);
        writeLog("the game's own LOAD GAME box asks about the load of %s for New Game Plus of %s, "
                 "since neither the game nor the mod could keep a copy of the autosave when the "
                 "save was chosen", offer.save.saveName, storyNameOf(offer.story));
        return;
    }
    if (ok && plan == AGAIN_AUTOSAVE_COPY)
        ok = copyAutosave(offer.story, copyNumber, why, sizeof(why));
    if (ok) ok = startGameLoad(root, nullptr, plan, why, sizeof(why));
    if (!ok) {
        writeLog("New Game Plus of %s did not start from %s, chosen in the save list, since %s",
                 storyNameOf(offer.story), offer.save.saveName, why);
        return;
    }
    pendLoad(&offer);
}

static void slotPicked(void* registers, void*) {
    if (!global_selectSavePlaced) return;
    AGAIN_TRY { slotPicking(registers); }
    AGAIN_EXCEPT {
        faultLine(&global_pickFaulted, "work at the save chosen in the save list for New Game Plus");
    }
}

static void listClosing(void* registers) {
    const uint64_t root = loaderHookRegister(registers,
                                             global_newGamePlusLayout->listRootRegister);
    SelectMark mark;
    if (!takeSelectMark(root, &mark) || newGamePlusStoryNow() != mark.offer.story) return;
    if (!showOffer(&mark.offer))
        writeLog("New Game Plus of %s did nothing after the save list was closed, since the Mod "
                 "Menu Framework did not show its box again", storyNameOf(mark.offer.story));
}

static void saveListClosed(void* registers, void*) {
    if (!global_selectSavePlaced) return;
    AGAIN_TRY { listClosing(registers); }
    AGAIN_EXCEPT {
        faultLine(&global_listClosedFaulted, "work at the closing of the save list for New Game Plus");
    }
}

static void newGamePlusButtonAsked(void* registers, void*) {
    if (!global_newGamePlusPlaced) return;
    AGAIN_TRY {
        const NewGamePlusLayout* layout = global_newGamePlusLayout;
        const uint64_t caller = stackWordAt(registers, layout->buttonReturnAt);
        if (caller == global_buttonReturn || caller == global_pictureReturn) {
            const int story = newGamePlusStoryNow();
            if (story != AGAIN_NOT_HANDLED && global_newGamePlusOffered[story]) {
                if (global_game == AGAIN_GAME_PART_TWO) {
                    const uint64_t rax = loaderHookRegister(registers, LOADER_REGISTER_RAX);
                    loaderHookSetRegister(registers, LOADER_REGISTER_RAX, (rax & ~0xFFull) | 1u);
                } else {
                    loaderHookSetRegister(registers, LOADER_REGISTER_RCX, 0);
                }
            }
        }
    }
    AGAIN_EXCEPT { faultLine(&global_buttonFaulted, "work at the New Game Plus button's test"); }
}

static void noteCandidateLocked(int story, const char* folder) {
    StoryOffer* offer = &global_storyOffer[story];
    for (int s = 0; s < AGAIN_STORIES; ++s)
        if (s != story) global_storyOffer[s].heldValid = 0;
    offer->heldValid = 1;
    formatInto(offer->heldFolder, sizeof(offer->heldFolder), "%s", folder);
    SaveCandidate* chosen = &offer->candidate[0];
    for (int c = 0; c < AGAIN_CANDIDATES; ++c) {
        SaveCandidate* one = &offer->candidate[c];
        if (one->present && strcmp(one->folder, folder) == 0) {
            chosen = one;
            break;
        }
        if (!one->present) chosen = one;
        else if (chosen->present && one->time < chosen->time) chosen = one;
    }
    chosen->present = 1;
    formatInto(chosen->folder, sizeof(chosen->folder), "%s", folder);
    chosen->time = GetTickCount64();
}

static void dropAnySaveStart(void) {
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    memset(&global_anySaveStart, 0, sizeof(global_anySaveStart));
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
}

static void armAnySaveStart(const PendingLoad* loaded) {
    const char* suffix = suffixOfFolder(loaded->folder, loaded->story);
    wchar_t path[AGAIN_PATH_CHARACTERS];
    char saveName[AGAIN_SAVE_NAME_BYTES];
    int complete = 0;
    if (!suffix || stagedPresent(suffix)
        || !savePathOf(global_savedataPath, loaded->folder, nullptr, path)
        || !readParamsFile(path, &complete, saveName, sizeof(saveName))) {
        writeLog("New Game Plus of %s starts from %s with the loadout the game keeps for it, "
                 "since the mod could not read whether the save is complete",
                 storyNameOf(loaded->story), loaded->saveName);
        return;
    }
    if (complete) return;
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    AnySaveStart* start = &global_anySaveStart;
    memset(start, 0, sizeof(*start));
    start->armed = 1;
    start->story = loaded->story;
    formatInto(start->folder, sizeof(start->folder), "%s", loaded->folder);
    formatInto(start->saveName, sizeof(start->saveName), "%s", loaded->saveName);
    start->time = GetTickCount64();
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
}

static int completionEntryOf(uint64_t table) {
    unsigned count = 0;
    if (!table || !readDword(table + global_newGamePlusLayout->recordCount, &count)
        || count > AGAIN_RECORDS_MOST)
        return -1;
    for (unsigned k = 0; k < count; ++k) {
        uint64_t id = 0;
        if (readQword(table + 8u * k, &id) && id == global_gameCompleteId) return (int)k;
    }
    return -1;
}

static int recordHeld(uint64_t table) {
    return completionEntryOf(table) >= 0;
}

static int writeAnySaveRecord(int story, char* why, size_t room) {
    uint64_t table = 0, gameplay = 0;
    if (!readQword(recordStoreAt(), &table) || !table
        || !readQword(global_gameSaveAt + AGAIN_CHECKPOINT_GAMEPLAY, &gameplay) || !gameplay) {
        formatInto(why, room, "the game's record of the save it holds was not there");
        return 0;
    }
    InterlockedExchange(&global_recordWriting, 1);
    ((RecordWriter)(uintptr_t)global_recordWriter)(global_gameCompleteId, 0);
    InterlockedExchange(&global_recordWriting, 0);
    if (!recordHeld(table)) {
        formatInto(why, room, "the game's table of chapter records was full");
        return 0;
    }
    const uint64_t completedAt = global_gameSaveAt + AGAIN_CHECKPOINT_COMPLETED
                               + 4u * (unsigned)story;
    unsigned completed = 0, difficulty = 0;
    if (!readDword(completedAt, &completed)) {
        formatInto(why, room, "the save's completed value could not be read");
        return 0;
    }
    if (completed != AGAIN_NOT_COMPLETED) return 1;
    if (!readDword(gameInfoNow() + global_newGamePlusLayout->heldDifficulty, &difficulty)
        || !writeDword(completedAt, difficulty)) {
        formatInto(why, room, "the save's completed value could not be written");
        return 0;
    }
    return 1;
}

static void startFromAnySave(int story) {
    AnySaveStart start;
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    start = global_anySaveStart;
    memset(&global_anySaveStart, 0, sizeof(global_anySaveStart));
    const int heldThere = story >= 0 && story < AGAIN_STORIES
                       && global_storyOffer[story].heldValid
                       && strcmp(global_storyOffer[story].heldFolder, start.folder) == 0;
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    if (!start.armed) return;
    char why[AGAIN_LINE_BYTES];
    why[0] = 0;
    if (start.story != story)
        formatInto(why, sizeof(why), "the game started New Game Plus of %s instead",
                   storyNameOf(story));
    else if (elapsedSince(GetTickCount64(), start.time) >= AGAIN_ANY_SAVE_WAIT)
        formatInto(why, sizeof(why), "more than five minutes passed between the load and the start");
    else if (!heldThere)
        formatInto(why, sizeof(why), "the game no longer held that save");
    if (why[0] || !writeAnySaveRecord(story, why, sizeof(why)))
        writeLog("New Game Plus of %s started from %s with the loadout the game keeps for it, "
                 "not the save's present one, since %s", storyNameOf(story), start.saveName,
                 why);
}

static void loadSucceeding(void* registers) {
    const NewGamePlusLayout* layout = global_newGamePlusLayout;
    if (layout->sourceRegister >= 0
        && (loaderHookRegister(registers, layout->sourceRegister) & 0xFFu))
        return;
    dropAnySaveStart();
    const uint64_t saver = loaderHookRegister(registers, LOADER_REGISTER_RDI);
    const int slot = (int)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_R13);
    if (slot < 0 || slot > AGAIN_AUTOSAVE_ENTRY) return;
    unsigned value = 0;
    char folder[AGAIN_NAME_BYTES];
    const int story = readDword(saver + global_saveLayout->saverJobStory, &value)
                    ? newGamePlusStoryOf(value) : AGAIN_NOT_HANDLED;
    ChoiceCopy choices = {};
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    PendingLoad* pending = &global_pendingLoad;
    if (pending->phase >= AGAIN_PENDING_STARTED && pending->story == story
        && pending->slot == slot) {
        pending->phase = AGAIN_PENDING_LOADED;
        pending->time = GetTickCount64();
        choices = pending->choices;
    }
    if (story == AGAIN_NOT_HANDLED)
        for (int s = 0; s < AGAIN_STORIES; ++s) global_storyOffer[s].heldValid = 0;
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    if (choices.held && !writeChoices(gameInfoNow(), &choices))
        choicesLost(story, "written back after the mod's load");
    if (story == AGAIN_NOT_HANDLED || !folderOfSlot(story, slot, folder)) return;
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    noteCandidateLocked(story, folder);
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
}

static void loadSucceeded(void* registers, void*) {
    if (!global_newGamePlusPlaced) return;
    AGAIN_TRY { loadSucceeding(registers); }
    AGAIN_EXCEPT { faultLine(&global_loadSeenFaulted, "notice of a load that succeeded"); }
}

static void selectModeWritten(unsigned create, int story);

static void startSeeing(void* registers) {
    const int mode = (int)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RDX);
    const int slot = (int)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_R9);
    unsigned value = 0;
    const int story = readDword(loaderHookRegister(registers, LOADER_REGISTER_R8), &value)
                    ? newGamePlusStoryOf(value) : AGAIN_NOT_HANDLED;
    if (mode == AGAIN_JOB_SAVE) {
        unsigned create = 0;
        if (global_game == AGAIN_GAME_PART_TWO)
            readDword(stackWordAt(registers, AGAIN_PART_TWO_START_INFO) + AGAIN_START_INFO_CREATE,
                      &create);
        else
            create = (unsigned)stackWordAt(registers, AGAIN_PART_ONE_CREATE_AT);
        char folder[AGAIN_NAME_BYTES];
        if (stackWordAt(registers, 0) == global_completionReturn && story != AGAIN_NOT_HANDLED
            && folderOfSlot(story, slot, folder)) {
            AcquireSRWLockExclusive(&global_newGamePlusLock);
            noteCandidateLocked(story, folder);
            ReleaseSRWLockExclusive(&global_newGamePlusLock);
        } else if (slot == AGAIN_AUTOSAVE_ENTRY && create >= AGAIN_CREATE_NEW_SAVE
                   && create <= AGAIN_CREATE_CHAPTER_SELECT) {
            if (global_game == AGAIN_GAME_PART_ONE) selectModeWritten(create, story);
            if ((create == AGAIN_CREATE_NEW_GAME_PLUS || create == AGAIN_CREATE_CHAPTER_SELECT)
                && story != AGAIN_NOT_HANDLED && global_anySavePlaced)
                startFromAnySave(story);
            else
                dropAnySaveStart();
            AcquireSRWLockExclusive(&global_newGamePlusLock);
            for (int s = 0; s < AGAIN_STORIES; ++s) global_storyOffer[s].heldValid = 0;
            ReleaseSRWLockExclusive(&global_newGamePlusLock);
        }
        return;
    }
    if (mode != AGAIN_JOB_LOAD) return;
    int failed = 0;
    PendingLoad lost = {};
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    PendingLoad* pending = &global_pendingLoad;
    if (pending->phase == AGAIN_PENDING_LOADING && pending->story == story) {
        if (slot == AGAIN_NO_SLOT) {
            lost = *pending;
            memset(pending, 0, sizeof(*pending));
            failed = 1;
        } else {
            pending->phase = AGAIN_PENDING_STARTED;
            pending->slot = slot;
            pending->time = GetTickCount64();
        }
    }
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    if (failed)
        writeLog("the game's load of %s for New Game Plus of %s did not start, since the game "
                 "found no save number for its folder", lost.saveName, storyNameOf(lost.story));
}

static void newGamePlusStartSeen(void* registers) {
    if (!global_newGamePlusPlaced) return;
    AGAIN_TRY { startSeeing(registers); }
    AGAIN_EXCEPT_UNLESS(global_recordWriting) {
        faultLine(&global_startSeenFaulted, "notice of a save or load for New Game Plus");
    }
}

static void newGamePlusLoadingEntered(void* registers) {
    if (!global_newGamePlusPlaced) return;
    uint64_t root = 0;
    char name[AGAIN_NAME_BYTES];
    if (!readQword(loaderHookRegister(registers, LOADER_REGISTER_RCX) + 8, &root) || !root
        || !readName(root + global_saveLayout->rootName[0], name))
        return;
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    PendingLoad* pending = &global_pendingLoad;
    if (pending->phase == AGAIN_PENDING_ASKED) {
        if (strcmp(pending->folder, name) == 0) {
            pending->phase = AGAIN_PENDING_LOADING;
            pending->time = GetTickCount64();
        } else {
            memset(pending, 0, sizeof(*pending));
        }
    }
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
}

static void watchPendingLoad(const SaveSnapshot* snapshot, ULONGLONG now, LineList* lines) {
    int failed = 0, unstarted = 0;
    PendingLoad lost = {};
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    PendingLoad* pending = &global_pendingLoad;
    if (pending->phase == AGAIN_PENDING_STARTED || pending->phase == AGAIN_PENDING_RUNNING) {
        int save = 0, load = 0;
        if (snapshot) slotUses(snapshot, pending->story, pending->slot, &save, &load);
        if (load) pending->phase = AGAIN_PENDING_RUNNING;
        else if (pending->phase == AGAIN_PENDING_RUNNING
                 || elapsedSince(now, pending->time) >= AGAIN_START_WAIT)
            failed = 1;
    } else if (pending->phase == AGAIN_PENDING_LOADED) {
        unstarted = elapsedSince(now, pending->time) >= AGAIN_LOADED_WAIT;
    } else if (pending->phase == AGAIN_PENDING_LOADING
               && elapsedSince(now, pending->time) >= AGAIN_PENDING_WAIT) {
        memset(pending, 0, sizeof(*pending));
    }
    if (failed || unstarted) {
        lost = *pending;
        memset(pending, 0, sizeof(*pending));
    }
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    if (failed)
        addLine(lines, "the game's load of %s for New Game Plus of %s did not succeed",
                lost.saveName, storyNameOf(lost.story));
    if (unstarted)
        addLine(lines, "New Game Plus of %s did not start after the load of %s, since the game "
                "did not go on from the load as the mod expected", storyNameOf(lost.story),
                lost.saveName);
}

static int selectStartGoesOn(uint64_t root, const PendingLoad* loaded) {
    const SelectStart* s = &loaded->choices.select;
    const NewGamePlusLayout* layout = global_newGamePlusLayout;
    unsigned chapter = 0, mode = 0;
    int ok = newGamePlusStoryNow() == loaded->story
          && readDword(root + layout->rootChapter, &chapter) && (int)chapter == s->chapter
          && readDword(root + layout->rootMode, &mode) && (int)mode >= 1
          && (unsigned)global_startChoice == s->choice && global_startSelect;
    if (ok && s->converted) {
        Conversion held;
        ok = conversionUnderWay(s->areaMode, &held) && held.entry == s->entry
          && held.task == s->task;
        int story = (int)held.story;
        uint64_t node = 0;
        if (ok) {
            AGAIN_TRY { node = taskNodeOf(global_orderedList(&story, 0), s->task); }
            AGAIN_EXCEPT { node = 0; }
        }
        ok = node != 0;
        if (ok) {
            AcquireSRWLockExclusive(&global_conversionLock);
            Conversion* c = &global_conversion;
            ok = c->worked && !c->created && c->task == s->task;
            if (ok) {
                c->taskNode = node;
                c->loaded = 1;
            }
            ReleaseSRWLockExclusive(&global_conversionLock);
        }
    }
    if (!ok) {
        char what[96];
        selectStartWords(s, what, sizeof(what));
        writeLog("%s did not start after the load of %s, since the game's pages were no longer "
                 "set for it", what, loaded->saveName);
    }
    return ok;
}

static void hidingAfterLoad(void* registers) {
    const NewGamePlusLayout* layout = global_newGamePlusLayout;
    if (layout->hidingReturn
        && stackWordAt(registers, layout->hidingReturnAt) != global_hidingReturn)
        return;
    const unsigned area = modeNow();
    const int areaConverted = selectPage(area) && conversionUnderWay(area, nullptr);
    if (global_game == AGAIN_GAME_PART_ONE && areaConverted)
        writeDword(global_modeAt, AGAIN_MODE_NONE);
    const int areaLeft = global_game == AGAIN_GAME_PART_TWO && areaConverted;
    PendingLoad loaded = {};
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    if (global_pendingLoad.phase >= AGAIN_PENDING_STARTED) {
        loaded = global_pendingLoad;
        memset(&global_pendingLoad, 0, sizeof(global_pendingLoad));
    }
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
    if (loaded.phase == AGAIN_PENDING_NONE) return;
    const uint64_t root = loaderHookRegister(registers, layout->hidingRootRegister);
    char name[AGAIN_NAME_BYTES];
    if (!readName(root + global_saveLayout->rootName[0], name)
        || strcmp(name, loaded.folder) != 0) {
        if (loaded.choices.select.present && areaLeft) writeDword(global_modeAt, AGAIN_MODE_NONE);
        writeLog("New Game Plus of %s did not start after the load of %s, since the load that "
                 "ended was not that save's", storyNameOf(loaded.story), loaded.saveName);
        return;
    }
    if (loaded.choices.select.present) {
        if (!selectStartGoesOn(root, &loaded)) {
            if (areaLeft) writeDword(global_modeAt, AGAIN_MODE_NONE);
            return;
        }
    } else if (newGamePlusStoryNow() != loaded.story || !newGamePlusStarting(root, 1)) {
        writeLog("New Game Plus of %s did not start after the load of %s, since the game's New "
                 "Game Plus pages were no longer set for its start", storyNameOf(loaded.story),
                 loaded.saveName);
        return;
    }
    if (loaded.choices.held && !writeChoices(gameInfoNow(), &loaded.choices))
        choicesLost(loaded.story, "written back after the mod's load");
    if (loaded.anySave) armAnySaveStart(&loaded);
    int faulted = 0;
    InterlockedExchange(&global_stepPassing, 1);
    AGAIN_TRY {
        ((NewGameStep)(uintptr_t)global_newGameStep)(root, (int)layout->lastStep);
    }
    AGAIN_EXCEPT { faulted = 1; }
    InterlockedExchange(&global_stepPassing, 0);
    if (faulted) {
        faultLine(&global_hidingFaulted, "start of New Game Plus after the load");
        return;
    }
    if (noStatePending(root))
        loaderHookSetRegister(registers, LOADER_REGISTER_RDX, global_idleRecord);
}

static void loadedHiding(void* registers, void*) {
    if (!global_newGamePlusPlaced) return;
    AGAIN_TRY { hidingAfterLoad(registers); }
    AGAIN_EXCEPT { faultLine(&global_hidingFaulted, "work at the menu's hiding after a load"); }
}

static int candidateDone(int story, const SaveCandidate* candidate, ULONGLONG now,
                         CompletedSave* save, int* complete) {
    memset(save, 0, sizeof(*save));
    *complete = 0;
    const char* suffix = suffixOfFolder(candidate->folder, story);
    wchar_t path[AGAIN_PATH_CHARACTERS];
    if (!suffix || !savePathOf(global_savedataPath, candidate->folder, nullptr, path)) return 1;
    if (stagedPresent(suffix)) return 0;
    if (!readParamsFile(path, complete, save->saveName, sizeof(save->saveName)))
        return elapsedSince(now, candidate->time) >= AGAIN_CANDIDATE_WAIT;
    numberedSaveName(story, candidate->folder, save->saveName, sizeof(save->saveName));
    if (saveFileFacts(path, save->written, &save->size)) {
        save->present = 1;
        formatInto(save->folder, sizeof(save->folder), "%s", candidate->folder);
    }
    return 1;
}

static void rememberCandidates(int story, ULONGLONG now) {
    SaveCandidate candidate[AGAIN_CANDIDATES];
    AcquireSRWLockShared(&global_newGamePlusLock);
    memcpy(candidate, global_storyOffer[story].candidate, sizeof(candidate));
    ReleaseSRWLockShared(&global_newGamePlusLock);
    int order[AGAIN_CANDIDATES], count = 0;
    for (int c = 0; c < AGAIN_CANDIDATES; ++c) {
        if (!candidate[c].present) continue;
        int at = count++;
        while (at > 0 && candidate[order[at - 1]].time > candidate[c].time) {
            order[at] = order[at - 1];
            --at;
        }
        order[at] = c;
    }
    int changed = 0;
    for (int i = 0; i < count; ++i) {
        const SaveCandidate* one = &candidate[order[i]];
        CompletedSave save;
        int complete = 0;
        if (!candidateDone(story, one, now, &save, &complete)) continue;
        AcquireSRWLockExclusive(&global_newGamePlusLock);
        StoryOffer* offer = &global_storyOffer[story];
        SaveCandidate* held = &offer->candidate[order[i]];
        if (held->present && held->time == one->time && strcmp(held->folder, one->folder) == 0) {
            memset(held, 0, sizeof(*held));
            if (save.present && one->time >= offer->lastLoadedTime) {
                changed |= differentSave(&offer->lastLoaded, &save);
                offer->lastLoaded = save;
                offer->lastLoadedTime = one->time;
            }
            if (save.present && complete) {
                for (int c = 0; c < AGAIN_CANDIDATES; ++c)
                    if (offer->candidate[c].present && offer->candidate[c].time < one->time)
                        memset(&offer->candidate[c], 0, sizeof(offer->candidate[c]));
                changed |= differentSave(&offer->remembered, &save);
                offer->remembered = save;
            }
        }
        ReleaseSRWLockExclusive(&global_newGamePlusLock);
    }
    if (changed) writeOfferFile(story);
}

static void refreshOffer(int story) {
    StoryOffer copy;
    AcquireSRWLockShared(&global_newGamePlusLock);
    copy = global_storyOffer[story];
    ReleaseSRWLockShared(&global_newGamePlusLock);
    const int anySave = anySaveOn();
    const CompletedSave* source = offerSourceOf(&copy, anySave);
    const int holds = source->present && rememberedHolds(story, source);
    const int completedHolds = source == &copy.remembered
        ? holds : copy.remembered.present && rememberedHolds(story, &copy.remembered);
    const int kept = copy.kept.present && keptUsable(story, &copy.kept);
    const int shower = messageBoxShowerFound();
    const int searched = shower && !holds && (source->present || kept);
    if (searched) {
        startCompletedSearch(story, anySave);
    } else {
        InterlockedExchange(&global_completedSavesGone[story], 0);
        InterlockedExchange(&global_newestFound[story], 0);
    }
    const int sameMode = global_searchAnySave[story] == anySave;
    const int gone = searched && sameMode && kept && global_completedSavesGone[story];
    const int newest = searched && sameMode && global_newestFound[story];
    InterlockedExchange(&global_newGamePlusOffered[story], shower && (holds || gone || newest));
    if (completedHolds && !(kept && sameSave(&copy.kept, &copy.remembered)))
        queueKeptCopy(story, &copy.remembered);
}

static void dropStaleSelectMark(ULONGLONG now) {
    AcquireSRWLockExclusive(&global_newGamePlusLock);
    if (global_selectMark.present && elapsedSince(now, global_selectMark.time) >= AGAIN_SHORT_WAIT
        && rootIdle(global_selectMark.offer.root))
        memset(&global_selectMark, 0, sizeof(global_selectMark));
    ReleaseSRWLockExclusive(&global_newGamePlusLock);
}

static void newGamePlusTick(ULONGLONG now) {
    if (!global_newGamePlusPlaced || !global_pathsKnown) return;
    findMessageBoxShower(now);
    dropStaleSelectMark(now);
    SaveSnapshot snapshot;
    const int read = readSaveSnapshot(&snapshot) && snapshot.worker;
    char lineText[AGAIN_LINES_MOST][AGAIN_LINE_BYTES];
    LineList lines = { 0, AGAIN_LINES_MOST, lineText };
    watchPendingLoad(read ? &snapshot : nullptr, now, &lines);
    if (!global_offerCheckTime || elapsedSince(now, global_offerCheckTime) >= AGAIN_SHORT_WAIT) {
        global_offerCheckTime = now;
        lookForNewSettings();
        for (int story = 0; story < AGAIN_STORIES; ++story) {
            if (!newGamePlusStory(story)) continue;
            rememberCandidates(story, now);
            refreshOffer(story);
        }
    }
    writeLines(&lines);
}


struct EndedSave {
    int       story;
    int       slot;
    int       save;
    ULONGLONG madeTime;
    int       staged;
};

struct GivenBack {
    int story;
    int save;
    int savedThrough;
    int recovery;
};

struct LendName {
    int       story;
    int       slot;
    int       save;
    ULONGLONG madeTime;
};

struct TickWork {
    char      lineText[AGAIN_TICK_LINES_MOST][AGAIN_LINE_BYTES];
    LineList  lines;
    int       endedCount;
    EndedSave ended[AGAIN_LENDS_MOST];
    int       givenCount;
    GivenBack given[AGAIN_LENDS_MOST];
    int       syncCount;
    LendName  sync[AGAIN_LENDS_MOST];
    int       recoveryStory;
    int       recoverySave;
    int       endSaves;
};

static TickWork  global_tickWork;
static LendState global_tickCopy;
static int       global_recoveryOwed[AGAIN_STORIES][AGAIN_EXTRAS];
static int       global_recoveryLined[AGAIN_STORIES][AGAIN_EXTRAS];
static int       global_recoverySurveyed = 0;
static ULONGLONG global_recoveryNextTry = 0;
static int       global_bootSyncSeen = 0;
static int       global_bootSyncDone = 0;
static ULONGLONG global_conditionAskedTime = 0;
static int       global_debugLined = 0;

typedef char     (*RootGameTest)(uint64_t root, int value);
typedef char     (*SyncRequest)(uint64_t manager);

static void findEndedSaves(const SaveSnapshot* snapshot, TickWork* work) {
    work->endedCount = 0;
    if (!copyLendState(&global_tickCopy)) return;
    for (int l = 0; l < AGAIN_LENDS_MOST; ++l) {
        const LendRecord* lend = &global_tickCopy.lend[l];
        int save = 0, load = 0;
        if (!lend->present || !lend->saveInUse) continue;
        slotUses(snapshot, lend->story, lend->slot, &save, &load);
        if (save) continue;
        EndedSave* ended = &work->ended[work->endedCount++];
        ended->story = lend->story;
        ended->slot = lend->slot;
        ended->save = lend->save;
        ended->madeTime = lend->madeTime;
        ended->staged = stagedPresent(global_extraSuffix[lend->story]
                                                        [lend->save - AGAIN_FIRST_EXTRA]);
    }
}

static void surveyRecovery(void) {
    for (int s = 0; s < AGAIN_STORIES; ++s)
        for (int i = 0; i < AGAIN_EXTRAS; ++i)
            global_recoveryOwed[s][i] = stagedNewer(s, AGAIN_FIRST_EXTRA + i);
    global_recoverySurveyed = 1;
}

static void updateLendLocked(LendRecord* lend, const SaveSnapshot* snapshot,
                             const TickWork* work) {
    int save = 0, load = 0;
    slotUses(snapshot, lend->story, lend->slot, &save, &load);
    if (save) {
        lend->saveSeen = 1;
        lend->saveInUse = 1;
    }
    if (load) lend->loadSeen = 1;
    if (lend->saveInUse && !save)
        for (int e = 0; e < work->endedCount; ++e) {
            const EndedSave* ended = &work->ended[e];
            if (ended->story != lend->story || ended->slot != lend->slot
                || ended->save != lend->save || ended->madeTime != lend->madeTime)
                continue;
            lend->saveInUse = 0;
            if (ended->staged) {
                lend->syncOwed = 1;
                lend->syncSeen = 0;
            }
            break;
        }
    if (!lend->syncOwed) return;
    if (syncUnderWay(snapshot)) {
        lend->syncSeen = 1;
    } else if (lend->syncSeen && syncIdle(snapshot)) {
        lend->syncOwed = 0;
        lend->syncSeen = 0;
    }
}

static int endAgedLocked(uint64_t worker, ULONGLONG now) {
    for (int c = 0; c < AGAIN_CONTEXTS_MOST; ++c) {
        LendContext* one = &global_lendState.context[c];
        if (one->present
            && (one->fromTick || elapsedSince(now, one->madeTime) >= AGAIN_SHORT_WAIT))
            memset(one, 0, sizeof(*one));
    }
    for (int l = 0; l < AGAIN_LENDS_MOST; ++l) {
        LendRecord* lend = &global_lendState.lend[l];
        if (!lend->present) continue;
        if (lend->claim.open
            && (lend->claim.fromTick || elapsedSince(now, lend->claim.time) >= AGAIN_LONG_WAIT))
            lend->claim.open = 0;
        restoreCountLocked(lend, worker);
    }
    for (int r = 0; r < AGAIN_REFUSALS_MOST; ++r) {
        LiveRefusal* one = &global_lendState.refusal[r];
        if (one->present && elapsedSince(now, one->madeTime) >= AGAIN_SHORT_WAIT)
            memset(one, 0, sizeof(*one));
    }
    for (int m = 0; m < AGAIN_REFUSAL_MARKS_MOST; ++m) {
        RefusalMark* mark = &global_refusalMark[m];
        if (mark->present && elapsedSince(now, mark->madeTime) >= AGAIN_LONG_WAIT)
            memset(mark, 0, sizeof(*mark));
    }
    int dropped = 0;
    for (int i = 0; i < AGAIN_STARTS_MOST; ++i) {
        StartInFlight* start = &global_startInFlight[i];
        if (start->present && elapsedSince(now, start->time) >= AGAIN_LONG_WAIT) {
            memset(start, 0, sizeof(*start));
            dropped = 1;
        }
    }
    return dropped;
}

static void repairLoadLocked(const SaveSnapshot* snapshot, ULONGLONG now) {
    LoadRepair* repair = &global_loadRepair;
    if (!repair->present) return;
    const SaverState* game = &snapshot->saver[AGAIN_SAVER_GAME];
    const int loading = (game->pending && game->requestMode == AGAIN_JOB_LOAD
                         && game->requestSlot == AGAIN_NO_SLOT)
                     || (saverHasJob(game) && game->jobMode == AGAIN_JOB_LOAD
                         && game->jobSlot == AGAIN_NO_SLOT);
    if (loading) {
        repair->seen = 1;
    } else if (repair->seen && !game->pending && !saverBusy(game)) {
        for (int i = 0; i < repair->count; ++i) {
            unsigned value = 0;
            if (readDword(repair->at[i], &value) && value == 0xFFFFFFFFu)
                writeDword(repair->at[i], repair->value[i]);
        }
        repair->present = 0;
    } else if (!repair->seen && elapsedSince(now, repair->madeTime) >= AGAIN_LONG_WAIT) {
        repair->present = 0;
    }
}

static int heldLocked(const LendRecord* lend, const SaveSnapshot* snapshot, ULONGLONG now) {
    int save = 0, load = 0;
    slotUses(snapshot, lend->story, lend->slot, &save, &load);
    return lend->claim.open || lend->saveInUse || save || load
        || startInFlightFor(lend->story, lend->slot) || contextOfLend(lend)
        || (lend->purpose == AGAIN_PURPOSE_RECOVERY && lend->syncOwed && lend->modSyncTime
            && elapsedSince(now, lend->modSyncTime) < AGAIN_LONG_WAIT);
}

static int dueBack(const LendRecord* lend, ULONGLONG now) {
    if (!lend->syncOwed || (!lend->saveSeen && !lend->loadSeen)) return 1;
    return global_settleTime > lend->madeTime
        || (lend->modSyncTime && !lend->syncSeen
            && elapsedSince(now, lend->modSyncTime) >= AGAIN_LONG_WAIT);
}

static void watchPageLocked(ULONGLONG now) {
    unsigned status = 0;
    if (!global_pageShown) {
        global_dialogQuietSince = 0;
        return;
    }
    if (!readDword(global_dialogStatusAt, &status)) return;
    if (status == AGAIN_DIALOG_SHOWN || status == AGAIN_DIALOG_RUNNING) {
        global_dialogQuietSince = 0;
        return;
    }
    if (!global_dialogQuietSince) global_dialogQuietSince = now;
    const ULONGLONG from = global_dialogQuietSince > global_pageShownTime
                         ? global_dialogQuietSince : global_pageShownTime;
    const ULONGLONG quiet = elapsedSince(now, from);
    const ULONGLONG press = (ULONGLONG)global_pressAcceptedTime;
    const int pressRecent = press && elapsedSince(now, press) < AGAIN_PRESS_RECENT;
    if ((quiet >= AGAIN_DIALOG_QUIET && !pressRecent) || quiet >= AGAIN_DIALOG_STALE)
        global_pageShown = 0;
}

static void tickLocked(const SaveSnapshot* snapshot, ULONGLONG now, TickWork* work) {
    unsigned char debugFolders = 0;
    if (global_savesOn && !global_debugLined && readByte(global_debugFoldersAt, &debugFolders)
        && debugFolders) {
        global_debugLined = 1;
        addLine(&work->lines, "the game's debug save folders were turned on; no save 21 to "
                "50 is saved or loaded while they are");
    }
    for (int l = 0; l < AGAIN_LENDS_MOST; ++l)
        if (global_lendState.lend[l].present)
            updateLendLocked(&global_lendState.lend[l], snapshot, work);
    if (endAgedLocked(snapshot->worker, now) && !InterlockedExchange(&global_startsLined, 1))
        addLine(&work->lines, "a SaveManager::Start was seen beginning and never seen "
                "returning; the mod stopped waiting for it");
    repairLoadLocked(snapshot, now);
    if (!snapshot->workerRunning)
        for (int l = 0; l < AGAIN_LENDS_MOST; ++l) {
            LendRecord* lend = &global_lendState.lend[l];
            if (!lend->present || heldLocked(lend, snapshot, now) || !dueBack(lend, now))
                continue;
            GivenBack* given = &work->given[work->givenCount++];
            given->story = lend->story;
            given->save = lend->save;
            given->savedThrough = lend->saveSeen;
            given->recovery = lend->purpose == AGAIN_PURPOSE_RECOVERY;
            giveBackLocked(lend, snapshot->worker, &work->lines);
        }
    if (global_savesOn && !global_bootSyncDone) {
        if (syncUnderWay(snapshot)) global_bootSyncSeen = 1;
        else if (global_bootSyncSeen && syncIdle(snapshot)) global_bootSyncDone = 1;
    }
    if (global_savesOn && global_bootSyncDone && global_recoverySurveyed && !global_pageShown
        && savesIdle(snapshot) && now >= global_recoveryNextTry) {
        int recovering = 0;
        for (int l = 0; l < AGAIN_LENDS_MOST; ++l)
            if (global_lendState.lend[l].present
                && global_lendState.lend[l].purpose == AGAIN_PURPOSE_RECOVERY)
                recovering = 1;
        for (int s = 0; s < AGAIN_STORIES && !recovering && work->recoveryStory < 0; ++s)
            for (int i = 0; i < AGAIN_EXTRAS && work->recoveryStory < 0; ++i)
                if (global_recoveryOwed[s][i] && !lendTo(s, AGAIN_FIRST_EXTRA + i)) {
                    work->recoveryStory = s;
                    work->recoverySave = AGAIN_FIRST_EXTRA + i;
                }
    }
    watchPageLocked(now);
    if (savesIdle(snapshot))
        for (int l = 0; l < AGAIN_LENDS_MOST; ++l) {
            const LendRecord* lend = &global_lendState.lend[l];
            if (!lend->present || !lend->syncOwed || lend->syncSeen
                || (lend->modSyncTime
                    && elapsedSince(now, lend->modSyncTime) < AGAIN_LONG_WAIT))
                continue;
            LendName* owed = &work->sync[work->syncCount++];
            owed->story = lend->story;
            owed->slot = lend->slot;
            owed->save = lend->save;
            owed->madeTime = lend->madeTime;
        }
    if (global_savesEnding && !global_savesEnded && !anyLend() && !global_pageShown)
        work->endSaves = 1;
}

static int rootTest(uint32_t slot, int* answer) {
    const uint64_t root = ((RootGameGetter)(uintptr_t)global_rootGameGetter)();
    uint64_t table = 0, test = 0;
    if (!root || !readQword(root, &table) || !readQword(table + slot, &test) || !inCode(test))
        return 0;
    *answer = ((RootGameTest)(uintptr_t)test)(root, 0) != 0;
    return 1;
}

static int askSyncCondition(void) {
    if (global_conditionFaulted) return 0;
    int answer = 0;
    AGAIN_TRY {
        int first = 0, second = 0;
        answer = rootTest(global_syncTestSlot[0], &first)
              && (first || (rootTest(global_syncTestSlot[1], &second) && second));
    }
    AGAIN_EXCEPT {
        answer = 0;
        faultLine(&global_conditionFaulted, "asking of the game's condition before a sync "
                  "(it asks for no sync this session)");
    }
    return answer;
}

static void requestSync(void) {
    AGAIN_TRY { ((SyncRequest)(uintptr_t)global_syncRequest)(global_saveManager); }
    AGAIN_EXCEPT { faultLine(&global_syncFaulted, "request for a sync of the game's saves"); }
}

static int recoverSave(int story, int save, LineList* lines) {
    SlotFacts facts;
    gatherSlotFacts(story, save, &facts);
    int slot = AGAIN_NO_SLOT;
    LendWhy why = {};
    AcquireSRWLockExclusive(&global_lendLock);
    AGAIN_TRY {
        int first = -1, relaxed = 0;
        if (lendTo(story, save))
            why.reason = AGAIN_WHY_TARGET_CARRIED;
        else if (usableSlots(story, save, AGAIN_FROM_TICK, 0, AGAIN_NO_SLOT, &facts, &first,
                             &relaxed, nullptr, &why))
            slot = lendSlot(story, save, first, AGAIN_PURPOSE_RECOVERY, currentKey(),
                            AGAIN_FROM_TICK, facts.targetStaged, lines, &why);
        LendRecord* lend = slot >= 0 ? lendTo(story, save) : nullptr;
        if (lend) {
            beginLendChange();
            lend->syncOwed = 1;
            lend->modSyncTime = GetTickCount64();
            endLendChange();
        }
    }
    AGAIN_EXCEPT {
        slot = AGAIN_NO_SLOT;
        why.reason = AGAIN_WHY_MANAGER_UNREAD;
    }
    ReleaseSRWLockExclusive(&global_lendLock);
    if (slot >= 0) return 1;
    global_recoveryNextTry = GetTickCount64() + AGAIN_LONG_WAIT;
    int* lined = &global_recoveryLined[story][save - AGAIN_FIRST_EXTRA];
    if (slot == AGAIN_NO_SLOT && !*lined) {
        *lined = 1;
        char words[AGAIN_LINE_BYTES];
        whyWords(&why, words, sizeof(words));
        addLine(lines, "Save Game %d of %s waits in the game's staging folder and was not "
                "written into its folder, since %s", save, storyNameOf(story), words);
    }
    return 0;
}

static int syncAskedFor(const TickWork* work) {
    int asked = 0;
    AcquireSRWLockExclusive(&global_lendLock);
    beginLendChange();
    AGAIN_TRY {
        const ULONGLONG now = GetTickCount64();
        for (int i = 0; i < work->syncCount; ++i) {
            const LendName* owed = &work->sync[i];
            LendRecord* lend = lendAt(owed->story, owed->slot);
            if (!lend || lend->save != owed->save || lend->madeTime != owed->madeTime
                || !lend->syncOwed || lend->syncSeen)
                continue;
            lend->modSyncTime = now;
            asked = 1;
        }
    }
    AGAIN_EXCEPT {}
    endLendChange();
    ReleaseSRWLockExclusive(&global_lendLock);
    return asked;
}

static void afterTick(TickWork* work, ULONGLONG now) {
    writeLines(&work->lines);
    work->lines.count = 0;
    for (int g = 0; g < work->givenCount; ++g) {
        const GivenBack* given = &work->given[g];
        if (given->recovery) {
            const int still = stagedNewer(given->story, given->save);
            global_recoveryOwed[given->story][given->save - AGAIN_FIRST_EXTRA] = 0;
            if (still)
                addLine(&work->lines, "Save Game %d of %s could not be written into its "
                        "folder from the game's staging folder; it stays there for this "
                        "session", given->save, storyNameOf(given->story));
        } else if (given->savedThrough && stagedNewer(given->story, given->save)) {
            addLine(&work->lines, "Save Game %d of %s waits in the game's staging folder, "
                    "newer than its folder; it is written into its folder at the next start",
                    given->save, storyNameOf(given->story));
        }
    }
    if (work->endSaves) savesOffForSession();
    if ((work->syncCount || work->recoveryStory >= 0)
        && elapsedSince(now, global_conditionAskedTime) >= AGAIN_CONDITION_WAIT) {
        global_conditionAskedTime = now;
        if (askSyncCondition()) {
            int request = 0;
            if (work->recoveryStory >= 0)
                request = recoverSave(work->recoveryStory, work->recoverySave, &work->lines);
            if (work->syncCount && syncAskedFor(work)) request = 1;
            if (request) requestSync();
        }
    }
    writeLines(&work->lines);
}

static void manageLends(void) {
    if (!global_savesOn && !anyPublishedLend() && !global_loadRepair.present) return;
    SaveSnapshot before;
    if (!readSaveSnapshot(&before) || !before.worker) return;
    TickWork* work = &global_tickWork;
    memset(work, 0, sizeof(*work));
    work->lines.most = AGAIN_TICK_LINES_MOST;
    work->lines.text = work->lineText;
    work->recoveryStory = -1;
    findEndedSaves(&before, work);
    if (global_savesOn && global_bootSyncDone && !global_recoverySurveyed) surveyRecovery();
    const ULONGLONG now = GetTickCount64();
    SaveSnapshot snapshot;
    AcquireSRWLockExclusive(&global_lendLock);
    if (readSaveSnapshot(&snapshot) && snapshot.worker) {
        beginLendChange();
        AGAIN_TRY { tickLocked(&snapshot, now, work); }
        AGAIN_EXCEPT {
            if (!InterlockedExchange(&global_tickFaulted, 1))
                addLine(&work->lines, "the mod's work at the save manager's update faulted; "
                        "that update's work was skipped");
        }
        endLendChange();
    }
    ReleaseSRWLockExclusive(&global_lendLock);
    afterTick(work, now);
}

static void tickWork(uint64_t manager) {
    if (manager != global_saveManager) return;
    uint64_t worker = 0;
    if (!readQword(manager + global_saveLayout->managerWorker, &worker) || !worker)
        return;
    if (!global_savesEnded && !global_savesOn) {
        char why[256];
        why[0] = 0;
        if (!global_selfTested) {
            const int tested = selfTest(why, sizeof(why));
            if (tested > 0) {
                InterlockedExchange(&global_selfTested, 1);
            } else if (tested < 0) {
                savesOffForSession();
                writeLog("saves 21 to 50 are not offered and the game's own save page "
                         "stands, since %s", why);
            }
            return;
        }
        const int known = global_pathsKnown ? 1 : readPaths(why, sizeof(why));
        if (known < 0) {
            savesOffForSession();
            writeLog("saves 21 to 50 are not offered and the game's own save page "
                     "stands, since %s", why);
            return;
        }
        if (!known) return;
        if (global_backupsPlaced) InterlockedExchange(&global_backupsOn, 1);
        InterlockedExchange(&global_savesOn, 1);
    }
    manageLends();
    deferredLoadTick(GetTickCount64());
    if (global_savesOn) newGamePlusTick(GetTickCount64());
}

static void saveTick(void* registers, void*) {
    if (!global_savesPlaced || !TryAcquireSRWLockExclusive(&global_tickLock)) return;
    AGAIN_TRY { tickWork(loaderHookRegister(registers, LOADER_REGISTER_RCX)); }
    AGAIN_EXCEPT {
        if (!InterlockedExchange(&global_tickFaulted, 1))
            writeLog("the mod's work at the save manager's update faulted; that "
                     "update's work was skipped");
    }
    ReleaseSRWLockExclusive(&global_tickLock);
}


static const char* const partOneChoicePattern =
    "41 3B C5 75 23 E8 ?? ?? ?? ?? 41 8B D6 48 8B C8 E8 ?? ?? ?? ?? 49 8B CF "
    "89 05 ?? ?? ?? ?? E8 ?? ?? ?? ?? E9 ?? ?? ?? ?? BE 01 00 00 00 3B C6 0F 85";
#define AGAIN_PART_ONE_CHOICE_BACK       6
#define AGAIN_PART_ONE_SOURCE_CALL       0x05
#define AGAIN_PART_ONE_ROW_CALL          0x10
#define AGAIN_PART_ONE_CHAPTER_WAY       0x2F
static const char* const partOneChapterWayPattern =
    "E8 ?? ?? ?? ?? 41 8B D6 48 8B C8 E8 ?? ?? ?? ?? ?? ?? ?? ?? ?? E8 ?? ?? ?? "
    "?? E9";
#define AGAIN_PART_ONE_INDEXED           0x10
static const char* const partOneIndexedCode = "8B D0 49 8B CF";
static const char* const partOneStepEightPattern =
    "83 BF ?? ?? ?? ?? FF 75 0C 8B 05 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 41 39 9F 90 "
    "47 00 00 75 ?? 41 39 9F 78 47 00 00 74 07 BA 07 00 00 00 EB ?? ?? ?? ?? ?? "
    "?? ?? 3B C1 0F 84 ?? ?? ?? ?? 3B C6 75 0D 48 8B CF E8 ?? ?? ?? ?? E9 ?? ?? "
    "?? ?? ?? ?? ?? ?? ?? ?? ?? 75";
#define AGAIN_PART_ONE_STEP_EIGHT_READ   0x2E
#define AGAIN_PART_ONE_STEP_EIGHT_WAY    0x4D
static const char* const partOneStepEightWayCode = "45 39 B7 A0 40 00 00";
static const char* const partOneCreatePattern =
    "48 8B 43 28 48 8D 54 24 78 48 8B CB 48 89 46 40 E8 ?? ?? ?? ?? 49 BE 25 23 "
    "22 84 E4 9C F2 CB 49 B9 B3 01 00 00 00 01 00 00 48 8B 00 ?? ?? ?? ?? ?? ?? "
    "?? ?? 74 28";
#define AGAIN_PART_ONE_CREATE_SITE       0x2C
static const char* const partOneCreateCode = "48 89 46 48 4C 39 6E 10";
static const char* const partOneStartStatePattern =
    "48 8B 59 08 80 BB ?? ?? ?? ?? 00 C6 83 ?? ?? ?? ?? 00 74 ?? 8B 05 ?? ?? ?? "
    "?? 83 F8 01 75 ?? E8 ?? ?? ?? ?? E8 ?? ?? ?? ?? EB ?? 83 F8 02 75 ?? E8";
#define AGAIN_PART_ONE_START_BACK        6
#define AGAIN_PART_ONE_START_FLAG        0x06
#define AGAIN_PART_ONE_START_MODE        0x14
static const char* const partOneStartStateCode = "40 53 48 83 EC 20";
static const char* const partOneModeListPattern =
    "40 53 48 83 EC 20 48 8B D9 B9 01 00 00 00 E8 ?? ?? ?? ?? 8B 10 39 15 ?? ?? "
    "?? ?? 7D 16 48 8D 15 ?? ?? ?? ?? C6 83 ?? ?? ?? ?? 01";
#define AGAIN_PART_ONE_MODE_LIST_CALL    0x0E
static const char* const partOneStoryNowPattern =
    "8B 05 ?? ?? ?? ?? 89 01 48 8B C1 C3 CC CC CC CC 40 53 48 83 EC 20 48 8B D9 "
    "33 D2 33 C9 E8 ?? ?? ?? ?? 48 8B C8 E8 ?? ?? ?? ?? F6 40 24 08";
static const char* const partOneOrderedPattern =
    "40 53 48 83 EC 20 48 63 01 48 8D 1D ?? ?? ?? ?? 84 D2 48 8D 0D ?? ?? ?? ?? "
    "48 0F 44 D9 4C 69 C0 ?? ?? ?? ?? 49 03 D8 84 D2 75 0A 83 3B 00 74 05";
#define AGAIN_ORDERED_STRIDE             0x20
static const char* const partOneGiveAllChaptersPattern =
    "8B 19 83 CD FF 44 8A 35 ?? ?? ?? ?? 83 EB 01 48 63 F3 78 39";
#define AGAIN_PART_ONE_GIVE_ALL_CHAPTERS 0x05
static const char* const partOneGiveAllEncountersPattern =
    "75 10 40 38 35 ?? ?? ?? ?? 74 1E BB FF FF FF 7F EB 17 41 83 FF 02 75 11 40 "
    "38 35 ?? ?? ?? ?? BB FF FF FF 7F 0F 45 C3 8B D8 41 8B CF E8";
#define AGAIN_PART_ONE_GIVE_ENCOUNTERS   0x02
#define AGAIN_PART_ONE_GIVE_CHAPTERS     0x18
static const char* const partOnePopulatePattern =
    "48 8B 86 ?? ?? ?? ?? 44 8A 35 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 83 E1 08 88 1D "
    "?? ?? ?? ?? 45 84 F6 74 0C 83 3D ?? ?? ?? ?? 01 41 B4 01 74 03 44 8A E3";
#define AGAIN_PART_ONE_POPULATE_NODE     0x03
#define AGAIN_PART_ONE_POPULATE_READ     0x07
#define AGAIN_PART_ONE_POPULATE_CLEAR    0x17
#define AGAIN_PART_ONE_LOADOUT_SITE      0x0E
static const char* const partOneLoadoutCode = "8B 88 A0 00 00 00";
#define AGAIN_PART_ONE_CHARACTER_CODE    0x4E
#define AGAIN_PART_ONE_CHARACTER_CALL    0x50
static const char* const partOneCharacterCode = "33 D2 E8";
static const char* const partOneBuilderPattern =
    "49 8B C9 4D 8B F8 E8 ?? ?? ?? ?? 49 8B 5F 50 ?? ?? ?? ?? ?? ?? 44 88 6D 09";
#define AGAIN_PART_ONE_SET_CALL          0x06
#define AGAIN_PART_ONE_BUILDER_SITE      0x0F
static const char* const partOneBuilderCode = "45 33 ED 83 F8 FF";
#define AGAIN_PART_ONE_RESOLVE_CODE      0x194
#define AGAIN_PART_ONE_RESOLVE_CALL      0x197

static const char* const partTwoChoicePattern =
    "41 3B C7 75 ?? E8 ?? ?? ?? ?? 8B D3 48 8B C8 E8 ?? ?? ?? ?? 89 05 ?? ?? ?? "
    "?? 41 8B CF E8 ?? ?? ?? ?? 8B 08 39 0D ?? ?? ?? ?? 0F 8D ?? ?? ?? ?? 41 C6 "
    "86 ?? ?? ?? ?? 01";
#define AGAIN_PART_TWO_CHOICE_BACK       6
#define AGAIN_PART_TWO_SOURCE_CALL       0x05
#define AGAIN_PART_TWO_ROW_CALL          0x0F
#define AGAIN_PART_TWO_MODE_LIST_CALL    0x1D
static const char* const partTwoChapterWayPattern =
    "E8 ?? ?? ?? ?? 8B D3 48 8B C8 E8 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 33 D2 33 "
    "C9 E8 ?? ?? ?? ?? 8B 88 38 48 00 00 41 89 8E ?? ?? ?? ?? 33 D2 33 C9";
#define AGAIN_PART_TWO_INDEXED           0x0F
#define AGAIN_PART_TWO_CHAPTER_WAY_MOST  0x400
static const char* const partTwoIndexedCode = "41 89 86 ?? ?? ?? ??";
static const char* const partTwoStepEightPattern =
    "83 F8 02 0F 84 ?? ?? ?? ?? 83 F8 01 75 ?? 8B C8 E8 ?? ?? ?? ?? 8B 08 39 0D "
    "?? ?? ?? ?? 0F 8D ?? ?? ?? ?? C6 87 ?? ?? ?? ?? 01";
#define AGAIN_PART_TWO_STEP_EIGHT_BACK   6
#define AGAIN_PART_TWO_STEP_EIGHT_JUMP   0x0C
static const char* const partTwoStepEightWayCode = "83 BB C8 40 00 00 05";
static const char* const partTwoCreatePattern =
    "48 8B 47 28 48 89 46 40 48 8D 54 24 40 48 8B CF E8 ?? ?? ?? ?? 48 8B 00 ?? "
    "?? ?? ?? ?? ?? ?? ?? 74 0E 48 B8 BE C4 3E 02 53 9D 96 6B 48 89 46 48 83 7E "
    "0C FF";
#define AGAIN_PART_TWO_CREATE_SITE       0x18
static const char* const partTwoCreateCode = "48 89 46 48 4C 39 76 10";
static const char* const partTwoRestorePattern =
    "48 8B 05 ?? ?? ?? ?? 4C 89 B0 ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? 4C 89 B0 ?? "
    "?? ?? ?? 83 7E 0C 00 75 18 8B 46 04 89 44 24 40 48 8D 54 24 40 48 8D 0D ?? "
    "?? ?? ?? E8 ?? ?? ?? ?? 48 8B 56 48 8B 0E E8 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? "
    "?? ?? ?? ?? ?? 48 89 88";
#define AGAIN_PART_TWO_FIRST_START_POINT  0x0A
#define AGAIN_PART_TWO_SECOND_CLEAR       0x0E
#define AGAIN_PART_TWO_SECOND_START_POINT 0x18
#define AGAIN_PART_TWO_RESTORE_SITE       0x45
static const char* const partTwoRestoreCode = "48 8B 4E 40 48 8B 05 ?? ?? ?? ??";
static const char* const partTwoSaveEndPattern =
    "88 91 ?? ?? ?? ?? 48 8B F9 8B 05 ?? ?? ?? ?? 84 D2 74 ?? 80 3D ?? ?? ?? ?? "
    "00 75 ?? FF C0 83 F8 01 77";
#define AGAIN_PART_TWO_SAVE_END_BACK     6
#define AGAIN_PART_TWO_SAVE_END_MODE     0x09
static const char* const partTwoSaveEndCode = "40 57 48 83 EC 20";
static const char* const partTwoOfferedPattern =
    "48 89 5C 24 08 57 48 83 EC 20 0F B6 3D ?? ?? ?? ?? 48 8D 4C 24 38 0F B6 1D "
    "?? ?? ?? ?? E8";
#define AGAIN_PART_TWO_STORY_CALL        0x1D
static const char* const partTwoStoryNowCode = "8B 05 ?? ?? ?? ?? 89 01 48 8B C1 C3";
static const char* const partTwoOrderedPattern =
    "40 53 48 83 EC 20 48 63 01 48 8D 1D ?? ?? ?? ?? 84 D2 48 8D 0D ?? ?? ?? ?? "
    "48 0F 44 D9 4C 69 C0 ?? ?? ?? ?? 49 03 D8 84 D2 75 0A 83 3B 00 74 05";
static const char* const partTwoChaptersPattern =
    "48 89 74 24 18 57 48 83 EC 20 8B 31 0F B6 EA 83 EE 01 48 63 FE 78 5B";
#define AGAIN_PART_TWO_CHAPTERS_BACK     5
static const char* const partTwoChaptersCode = "48 89 6C 24 10";
static const char* const partTwoPlacePattern =
    "8B 44 24 40 48 8D 4C 24 20 B2 01 89 44 24 20 E8 ?? ?? ?? ?? 48 8D 54 24 28 "
    "48 89 44 24 30 49 8B CF 48 8B F8 E8 ?? ?? ?? ?? 48 8D 54 24 38 49 8B CF 48 "
    "8B 18 E8 ?? ?? ?? ?? 4C 8B C3 48 8B CF 48 8B 10 E8 ?? ?? ?? ?? ?? ?? ?? ?? "
    "?? ?? E8 ?? ?? ?? ?? 33 DB 4C 8B F0 BE FF FF FF FF";
#define AGAIN_PART_TWO_PLACE_SITE        0x47
static const char* const partTwoPlaceCode = "41 8B CC 44 8B E8";
static const char* const partTwoAreaPattern =
    "48 89 6C 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 B8 60 14 00 00 E8 "
    "?? ?? ?? ?? 48 2B E0 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 50 14 00 00 "
    "33 DB 44 0F B6 E2 83 B9 D8 00 00 00 FF";
#define AGAIN_PART_TWO_AREA_BACK         5
static const char* const partTwoAreaCode = "48 89 5C 24 08";
static const char* const partTwoPopulatePattern =
    "49 8B 8E ?? ?? ?? ?? E8 ?? ?? ?? ?? 0F B6 F8 0F B6 1D ?? ?? ?? ?? C6 05 ?? "
    "?? ?? ?? 00 84 DB 74 05 E8 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 40 84 FF";
#define AGAIN_PART_TWO_POPULATE_NODE     0x03
#define AGAIN_PART_TWO_POPULATE_READ     0x0F
#define AGAIN_PART_TWO_POPULATE_CLEAR    0x16
#define AGAIN_PART_TWO_LOADOUT_SITE      0x26
static const char* const partTwoLoadoutCode = "66 C7 05 ?? ?? ?? ?? 00 00";
#define AGAIN_PART_TWO_CHARACTER_CODE    0x4C
#define AGAIN_PART_TWO_CHARACTER_CALL    0x53
static const char* const partTwoCharacterCode = "49 8B 8E ?? ?? ?? ?? E8";
static const char* const partTwoBuilderPattern =
    "4C 8B F1 33 D2 49 8B C9 E8 ?? ?? ?? ?? 4C 63 E0 33 F6 8D 4E 02 48 8B 5B 50";
#define AGAIN_PART_TWO_SET_CALL          0x08
#define AGAIN_PART_TWO_BUILDER_SITE      0x19
#define AGAIN_PART_TWO_BUILDER_CONTINUE  0x08
static const char* const partTwoBuilderCode = "4D 8D AE 98 14 00 00";
#define AGAIN_PART_TWO_RESOLVE_CODE      0x19D
#define AGAIN_PART_TWO_RESOLVE_CALL      0x1A0

static const char* const partTwoEncounterQuestionPattern =
    "48 8D 15 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? E9 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? "
    "?? ?? ?? ?? ?? ?? ?? 48 83 EC 28 48 8D 05 ?? ?? ?? ?? 49 B8 A5 26 CE CC 65 "
    "7D 45 CB";
static const char* const partTwoCinematicQuestionPattern =
    "48 8D 15 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? E9 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? "
    "?? ?? ?? ?? ?? ?? ?? 48 83 EC 28 48 8D 05 ?? ?? ?? ?? 49 B8 65 2F 4B 74 60 "
    "D5 69 4E";
#define AGAIN_QUESTION_CODE              0x00
#define AGAIN_QUESTION_NATIVE            0x07
#define AGAIN_QUESTION_CONSTRUCTOR       0x0E
#define AGAIN_QUESTION_REGISTRAR         0x24
#define AGAIN_QUESTION_ID                0x2D
#define AGAIN_QUESTION_MODE_READ         0x02
static const char* const questionFunctionCode[AGAIN_QUESTIONS] = {
    "33 C0 83 3D ?? ?? ?? ?? 01 0F 94 C0 48 89 01 48 8B C1 C3",
    "33 C0 83 3D ?? ?? ?? ?? 02 0F 94 C0 48 89 01 48 8B C1 C3",
};
static const char* const nativeConstructorCode =
    "48 8D 05 ?? ?? ?? ?? 48 89 51 08 48 89 01 48 8B C1 C3";

static const char* const partTwoStartScriptPattern =
    "48 8B 46 28 48 89 05 ?? ?? ?? ?? 48 8B 96 E0 00 00 00 48 89 B5 C8 00 00 00 "
    "48 85 D2 0F 84 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 41 B8 01 00 00 00 48 8D 4C "
    "24 48 E8";
#define AGAIN_PART_TWO_START_SCRIPT_SKIP   0x1C
#define AGAIN_PART_TWO_START_SCRIPT_BEFORE 0x22
#define AGAIN_PART_TWO_START_SCRIPT_CALL   0x34
#define AGAIN_PART_TWO_START_SCRIPT_AFTER  0x39
static const char* const partTwoStartScriptBeforeCode = "4C 8D 8D C8 00 00 00";
static const char* const partTwoStartScriptAfterCode = "E9 ?? ?? ?? ??";
static const char* const partTwoRestartPattern =
    "55 41 56 41 57 48 8D 6C 24 B9 48 81 EC B0 00 00 00 48 8B 05 ?? ?? ?? ?? 48 "
    "33 C4 48 89 45 37 0F B6 FA 44 0F B6 F9 33 D2 48 8D 0D";
#define AGAIN_PART_TWO_RESTART_BACK      5
static const char* const partTwoRestartCode = "48 89 7C 24 18";
static const char* const partTwoCommitPattern =
    "55 56 57 41 54 41 55 41 56 41 57 48 81 EC 90 00 00 00 C5 F8 29 B4 24 80 00 "
    "00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 70 4D 8B E1 4D 63 F0 44 89 "
    "74 24 58 48 8B DA 4C 8B F9 48 8D 3D ?? ?? ?? ?? 48 89 7C 24 68 48 8D 05 ?? "
    "?? ?? ?? 48 89 44 24 20 41 B9 75 00 00 00";
#define AGAIN_PART_TWO_COMMIT_BACK       5
static const char* const partTwoCommitCode = "48 89 5C 24 10";
static const char* const partTwoEncounterRestartPattern =
    "55 57 41 56 48 81 EC 90 00 00 00 0F B6 E9 48 89 B4 24 B0 00 00 00 0F B6 F2 "
    "33 C9 33 D2 E8 ?? ?? ?? ?? 48 BA E9 BB 39 B5 07 7D 8E 08";
#define AGAIN_PART_TWO_ENCOUNTER_RESTART_BACK 5
static const char* const partTwoEncounterRestartCode = "48 89 5C 24 10";

static const char* const modeReadCode = "8B 05 ?? ?? ?? ??";
#define AGAIN_MODE_READ_BYTES 6
static const char* const resolveCode = "48 8B CB E8";

enum SavePlaceIndex {
    savePlaceDisplayNumber, savePlaceLookupEnd, savePlacePageList, savePlaceFill,
    savePlaceRowCount, savePlaceRowFile, savePlaceRowData, savePlaceRowName,
    savePlaceRowDelete, savePlaceRowDetails, savePlaceSavingEntered,
    savePlaceLoadingEntered, savePlaceNewSaveNamed, savePlacePageEvent,
    savePlaceTick, savePlaceStartExit, savePlaceWorkerStart,
    savePlaceBackupAfterAutosave, savePlaceBackupAtOnce, savePlaceBackupCount,
    savePlaceSuffixTables, savePlaceSyncCondition, savePlaceSavedata,
    savePlaceGamedata, savePlaceRecordGetter, savePlaceParamsCall,
    savePlaceNewGamePlusPress, savePlaceNewGamePlusTest, savePlaceNewGamePlusButton,
    savePlaceLoadSucceeded, savePlaceNewGameStep, savePlaceLoadedHiding,
    savePlaceModifiersTest, savePlaceSlotPicked, savePlaceListClosed,
    savePlaceRecordWriter,
    savePlaceCount
};

struct SavePlace {
    const char* pattern;
    int         siteAt;
    const char* moved;
};

static const char* const savePlaceName[savePlaceCount] = {
    "the save number shown", "the save folder lookup's end", "the save page's list "
    "request", "the save list's fill", "the save list's row count", "the save "
    "list's row widgets", "the save list's row data", "the save list's chosen "
    "name", "the save list's delete prompt", "the save list's details", "the "
    "start of a save", "the start of a load", "the new save's name", "the save "
    "page's events", "the save manager's update", "the end of SaveManager::Start",
    "the save worker's start", "the backup after an autosave", "the backup asked "
    "for at once", "the count of saves before a backup", "the save folder "
    "suffix tables", "the game's sync condition", "the savedata folder", "the "
    "gamedata folder", "the playthrough record", "the number written into "
    "params.json", "the New Game Plus button's press", "the New Game Plus button's test",
    "the New Game Plus button", "the end of a load that succeeded", "the new game's steps",
    "the menu's hiding after a load", "the test of the loaded save's difficulty",
    "the save chosen in the save list", "the closing of the save list",
    "the writer of the completion record",
};

static const char* const displayNumberPattern =
    "8D 41 01 83 F9 13 76 05 B8 FF FF FF FF C3";
static const char* const rowFilePattern = "85 D2 78 23 3B 91 60 85 00 00 73 1B";
static const char* const rowDataPattern =
    "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 F0 ED FF FF";
static const char* const recordGetterPattern =
    "48 89 5C 24 10 57 48 83 EC 30 48 8B 0D ?? ?? ?? ?? 48 8B FA 48 85 C9 75 78 E8";
static const char* const paramsCallPattern = "E8 ?? ?? ?? ?? 3B C6 74 ?? 3B 1D";

static const char* const partOneLookupEndPattern =
    "FF C7 48 83 C6 08 83 FF 16 0F 8C ?? ?? ?? ?? B8 FF FF FF FF EB 02 8B C7 48 8B "
    "9C 24 70 04 00 00";
static const char* const partOnePageListPattern =
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 20 57 48 83 EC 30 48 8B D9 41 0F B6 "
    "F0 48 8D 4C 24 50 49 8B F9 48 8B EA";
static const char* const partOneFillPattern =
    "48 89 5C 24 18 55 56 57 48 83 EC 50 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 "
    "48 48 8D A9 B0 00 00 00 48 8B F2";
static const char* const partOneRowCountPattern =
    "40 53 48 83 EC 20 4C 8B CA 4C 8D 05 ?? ?? ?? ?? 48 8B D9 48 BA 25 23 22 84 E4 "
    "9C F2 CB B9 0F 00 00 00";
static const char* const partOneRowNamePattern =
    "48 83 EC 28 4D 8B C8 4D 85 C0 74 2C 3B 91 60 85 00 00";
static const char* const partOneRowDeletePattern =
    "48 89 5C 24 08 48 89 6C 24 10 56 57 41 56 48 83 EC 20 48 63 EA 4C 8B F1 E8";
static const char* const partOneRowDetailsPattern =
    "48 89 5C 24 20 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 70 48 8B 05 ?? ?? ?? "
    "?? 48 33 C4 48 89 44 24 60 4C 8D 35 ?? ?? ?? ?? 4C 63 FA";
static const char* const partOneSavingEnteredPattern =
    "48 89 5C 24 10 48 89 6C 24 18 56 57 41 57 48 83 EC 40 48 8B 79 08 4C 8D 3D";
static const char* const partOneLoadingEnteredPattern =
    "48 89 5C 24 10 57 48 83 EC 30 48 8B 59 08 33 D2 48 8B 0D";
static const char* const partOneNewSaveNamedPattern =
    "48 89 5C 24 10 48 89 6C 24 20 56 57 41 56 48 83 EC 50 48 8B 05 ?? ?? ?? ?? 48 "
    "33 C4 48 89 44 24 40 48 8B F1 33 DB 33 C9 49 8B E8";
static const char* const partOnePageEventPattern =
    "48 B8 54 04 3D 2A 31 68 AD A0 48 39 02";
static const char* const partOneSaveTickPattern =
    "4C 8B DC 57 48 81 EC 80 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 68 "
    "48 83 B9 D8 05 00 00 00";
static const char* const partOneStartExitPattern =
    "E8 ?? ?? ?? ?? 0F B6 C3 48 81 C4 10 01 00 00 41 5F 41 5E 41 5C 5F 5E 5B 5D C3";
static const char* const partOneWorkerStartPattern =
    "4C 8B DC 55 53 49 8D AB 18 FF FF FF 48 81 EC D8 01 00 00 48 8B 05 ?? ?? ?? ?? "
    "48 33 C4 48 89 85 B0 00 00 00 8B 01 48 8B D9";
static const char* const partOneBackupAutosavePattern =
    "38 5E 5D 0F 84 ?? ?? ?? ?? 83 7E 54 14 0F 85 ?? ?? ?? ?? 48 39 1D ?? ?? ?? ?? "
    "0F 84 ?? ?? ?? ?? 48 89 AC 24 C8 00 00 00";
static const char* const partOneBackupAtOncePattern =
    "48 89 5C 24 18 57 48 81 EC 90 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 "
    "24 88 00 00 00 48 8B 99 D8 05 00 00 48 8B F9 48 85 DB 0F 84";
static const char* const partOneBackupCountPattern = "83 FF 14 0F 9C C0 48 8B 4C 24 60";
static const char* const partOneSuffixTablesPattern =
    "4C 8D 25 ?? ?? ?? ?? 4C 8B F2 4C 8D 2D ?? ?? ?? ?? 48 8B E9 4C 8D 3D";
static const char* const partOneSyncConditionPattern =
    "89 7E 40 E8 ?? ?? ?? ?? 48 8B C8 48 8B 10 FF 92 58 04 00 00 84 C0 75 1B E8 ?? "
    "?? ?? ?? 33 D2 48 8B 08 4C 8B 81 70 04 00 00 48 8B C8 41 FF D0";
static const char* const partOneSavedataPattern =
    "48 8B 03 4C 8D 0D ?? ?? ?? ?? 4C 8D 05 ?? ?? ?? ?? BA 00 04 00 00 48 8D 8D F0 "
    "04 00 00";

static const char* const partTwoLookupEndPattern =
    "FF C3 48 83 C6 08 83 FB 16 0F 8C ?? ?? ?? ?? B8 FF FF FF FF EB 02 8B C3 48 8B "
    "BC 24 80 04 00 00";
static const char* const partTwoPageListPattern =
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 20 57 48 83 EC 30 48 8B D9";
static const char* const partTwoFillPattern =
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 40 48 8B FA 48 8B D9 "
    "33 D2 48";
static const char* const partTwoRowCountPattern = "40 53 48 83 EC 20 48 8B C2 48 8B D9 48 BA";
static const char* const partTwoRowNamePattern = "48 83 EC 28 4D 8B C8 4D 85 C0 74 2F";
static const char* const partTwoRowDeletePattern = "48 89 5C 24 10 55 57 41 56 48 83 EC 20";
static const char* const partTwoRowDetailsPattern =
    "48 89 5C 24 20 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 50 48 8B 05 ?? ?? ?? "
    "?? 48 33 C4 48 89 44 24 40 49 8B D8";
static const char* const partTwoSavingEnteredPattern = "40 56 48 83 EC 50 48 8B 71 08 33 D2";
static const char* const partTwoLoadingEnteredPattern =
    "48 89 5C 24 10 57 48 83 EC 30 48 8B 79 08 33";
static const char* const partTwoNewSaveNamedPattern =
    "48 89 5C 24 10 48 89 6C 24 20 56 57 41 56 48 83 EC 60 48 8B 05 ?? ?? ?? ?? 48 "
    "33 C4 48 89 44 24 50 48";
static const char* const partTwoPageEventPattern =
    "48 B8 54 04 3D 2A 31 68 AD A0 48 39 02 74";
static const char* const partTwoSaveTickPattern = "48 8B C4 55 53 48 8D 68 A1 48 81 EC A8";
static const char* const partTwoStartExitPattern =
    "E8 ?? ?? ?? ?? 90 0F B6 C3 48 81 C4 28 01 00 00 41 5F 41 5E 41 5D 41 5C 5F 5E "
    "5B 5D C3";
static const char* const partTwoWorkerStartPattern =
    "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 55 41 54 41 55 41 56 41 57 48 8D "
    "AC 24 30 FF FF FF 48 81 EC D0 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 "
    "C0 00 00 00 48 8B D9 48";
static const char* const partTwoBackupAutosavePattern =
    "4C 8B DC 55 57 49 8D 6B A1 48 81 EC B8 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 "
    "48 89 45 37 48 83 B9 A8 05 00 00 00 48 8B F9 0F 84";
static const char* const partTwoBackupAtOncePattern =
    "48 89 5C 24 18 48 89 7C 24 20 55 48 8D 6C 24 A9 48 81 EC A0 00 00 00 48 8B 05 "
    "?? ?? ?? ?? 48 33 C4 48 89 45 47 48 8B B9 A8 05 00 00 48 8B D9 48 85 FF 0F 84";
static const char* const partTwoBackupCountPattern = "83 FF 14 0F 9C C0 48 8B 4D F8 48 33";
static const char* const partTwoSuffixTablesPattern =
    "48 8D 0D ?? ?? ?? ?? 48 8B 84 D9 ?? ?? ?? ?? 48 8B 5C 24 48";
static const char* const partTwoSyncConditionPattern =
    "89 7B 38 E8 ?? ?? ?? ?? 48 8B C8 48 8B 10 FF 92 30 04 00 00 84 C0 75 1B E8 ?? "
    "?? ?? ?? 33 D2 48 8B 08 4C 8B 81 48 04 00 00 48 8B C8 41 FF D0";
static const char* const partTwoSavedataPattern =
    "4C 8D 0D ?? ?? ?? ?? 4C 8D 05 ?? ?? ?? ?? BA 00 04 00 00 48 8D 8D 00 06 00 00";
static const char* const partTwoGamedataPattern =
    "48 8D 0D ?? ?? ?? ?? 80 3D ?? ?? ?? ?? 00 74 38 E8 ?? ?? ?? ?? 48 8D 0D ?? ?? "
    "?? ?? 48 89 4C 24 28 48 8D 0D ?? ?? ?? ?? 48 89 4C 24 20 4C 8B C8 4C 8D 05";

static const char* const partOneNewGamePlusPressPattern =
    "48 B9 A9 86 E1 E4 53 4E 94 33 48 3B C1 0F 84";
static const char* const partOneNewGamePlusTestPattern =
    "48 63 05 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? 8B 0C 81 32 C0 38 05 ?? ?? ?? ?? 75 05 83 F9 FF "
    "74 02 B0 01 C3";
static const char* const partOneNewGamePlusButtonPattern =
    "E8 ?? ?? ?? ?? E8 ?? ?? ?? ?? 33 DB 84 C0 74 1B 48 8D 4C 24 20 E8 ?? ?? ?? ?? 48 8B C8 8B 05";
static const char* const partOneLoadSucceededPattern =
    "48 8B 47 18 48 8D 55 E0 48 8D 4D F0 48 89 45 F0 E8 ?? ?? ?? ?? 83 7F 08 02 0F 85 ?? ?? ?? "
    "?? B8 FF FF FF FF B9 14 00 00 00";
static const char* const partOneNewGameStepPattern =
    "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 41 54 41 55 41 56 41 57 48 83 EC 40 4C 8B "
    "3D ?? ?? ?? ?? 33 DB 44 8B C2 48 8B F9 85 D2";
static const char* const partOneLoadedHidingPattern =
    "48 8D 15 ?? ?? ?? ?? C6 83 95 0A 00 00 01 48 8B CB 48 83 C4 20 5B E9";
static const char* const partOneModifiersTestPattern =
    "83 F8 02 0F 85 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 83 B9 A0 40 00 00 ?? 74 0D";
static const char* const partOneSlotPickedPattern =
    "8B 8E 9C 0A 00 00 E8 ?? ?? ?? ?? 84 C0 74 11 48 8B 06 48 8B CE FF 90 00 05 00 00 E9";
static const char* const partOneListClosedPattern =
    "48 85 DB 74 04 33 C9 FF D3 48 8B 06 48 8B CE FF 90 B0 04 00 00";
static const char* const partOneRecordWriterPattern =
    "4C 8B DC 49 89 5B 08 49 89 6B 10 49 89 73 18 57 41 54 41 55 41 56 41 57 48 83 EC 40 48 8B "
    "05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 38 48 8B D9 33 FF 49 8D 4B C8 49 89 7B C8 E8 ?? ?? ?? "
    "?? 48 8B 05 ?? ?? ?? ?? 48 85 C0 74 09 48 39 3D ?? ?? ?? ?? 75";

static const char* const partTwoNewGamePlusPressPattern =
    "48 B8 A9 86 E1 E4 53 4E 94 33 48 3B F0 0F 85 ?? ?? ?? ?? B2 01 49 8B CE E8";
static const char* const partTwoNewGamePlusTestPattern =
    "48 89 5C 24 08 57 48 83 EC 20 0F B6 3D ?? ?? ?? ?? 48 8D 4C 24 38 0F B6 1D ?? ?? ?? ?? E8 "
    "?? ?? ?? ?? 8B 0D ?? ?? ?? ?? 39 08 75 05 40 84 FF 75 18 48 8D 4C 24 40 E8 ?? ?? ?? ?? 8B "
    "0D ?? ?? ?? ?? 39 08 75 08 84 DB 74 04 B0 01 EB 02 32 C0 80 3D ?? ?? ?? ?? 00 75 0F 84 C0 "
    "75 0B";
static const char* const partTwoNewGamePlusButtonPattern =
    "E8 ?? ?? ?? ?? 48 8B C8 E8 ?? ?? ?? ?? E9 ?? ?? ?? ?? 80 3D ?? ?? ?? ?? 00 0F 84";
static const char* const partTwoLoadSucceededPattern =
    "83 7F 04 02 0F 85 ?? ?? ?? ?? 41 8B D5 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 83 3D ?? ?? ?? ?? "
    "FF 0F 85";
static const char* const partTwoNewGameStepPattern =
    "48 89 5C 24 18 48 89 74 24 20 57 48 83 EC 40 8B F2 48 8B F9 33 D2 33 C9 E8 ?? ?? ?? ?? 48 "
    "8B D8 85 F6";
static const char* const partTwoLoadedHidingPattern =
    "40 57 48 83 EC 20 88 91 19 0A 00 00 48 8B F9";
static const char* const partTwoModifiersTestPattern =
    "83 F8 02 0F 85 ?? ?? ?? ?? 33 D2 33 C9 E8 ?? ?? ?? ?? 83 B8 C8 40 00 00 ?? 74";
static const char* const partTwoSlotPickedPattern =
    "8B 87 20 0A 00 00 A9 FA FF FF FF 75 16 83 F8 04 74 11 48 8B 07 48 8B CF FF 90 E8 04 00 00";
static const char* const partTwoListClosedPattern =
    "48 85 DB 74 04 33 C9 FF D3 48 8B 07 48 8B CF FF 90 90 04 00 00";
static const char* const partTwoRecordWriterPattern =
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 48 83 EC 40 48 8B "
    "05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 38 48 8B D9 48 8D 3D ?? ?? ?? ?? 48 89 7C 24 30 48 8D "
    "05 ?? ?? ?? ?? 48 89 44 24 20 41 B9 75 00 00 00 4C 8D 05 ?? ?? ?? ?? 48 8B D7 48 8B CF E8 "
    "?? ?? ?? ?? 90 48 8B 0D ?? ?? ?? ?? 48 85 C9 74 0A 48 83 3D ?? ?? ?? ?? 00 75";

static const SavePlace partOneSavePlaces[savePlaceCount] = {
    { displayNumberPattern, 0, "8D 41 01 83 F9 13" },
    { partOneLookupEndPattern, 0x18, "48 8B 9C 24 70 04 00 00" },
    { partOnePageListPattern, 0, "48 89 5C 24 08" },
    { partOneFillPattern, 0, "48 89 5C 24 18" },
    { partOneRowCountPattern, 0, "40 53 48 83 EC 20" },
    { rowFilePattern, 4, "3B 91 60 85 00 00" },
    { rowDataPattern, 0, "48 89 5C 24 18" },
    { partOneRowNamePattern, 0, "48 83 EC 28 4D 8B C8" },
    { partOneRowDeletePattern, 0, "48 89 5C 24 08" },
    { partOneRowDetailsPattern, 0, "48 89 5C 24 20" },
    { partOneSavingEnteredPattern, 0, "48 89 5C 24 10" },
    { partOneLoadingEnteredPattern, 0, "48 89 5C 24 10" },
    { partOneNewSaveNamedPattern, 0, "48 89 5C 24 10" },
    { partOnePageEventPattern, 0, "48 B8 54 04 3D 2A 31 68 AD A0" },
    { partOneSaveTickPattern, 0, "4C 8B DC 57 48 81 EC 80 00 00 00" },
    { partOneStartExitPattern, 5, "0F B6 C3 48 81 C4 10 01 00 00" },
    { partOneWorkerStartPattern, 0, "4C 8B DC 55 53" },
    { partOneBackupAutosavePattern, 0x20, "48 89 AC 24 C8 00 00 00" },
    { partOneBackupAtOncePattern, 0, "48 89 5C 24 18" },
    { partOneBackupCountPattern, 0, "83 FF 14 0F 9C C0" },
    { partOneSuffixTablesPattern, -1, nullptr },
    { partOneSyncConditionPattern, -1, nullptr },
    { partOneSavedataPattern, -1, nullptr },
    { nullptr, -1, nullptr },
    { recordGetterPattern, -1, nullptr },
    { paramsCallPattern, -1, nullptr },
    { partOneNewGamePlusPressPattern, 0, "48 B9 A9 86 E1 E4 53 4E 94 33" },
    { partOneNewGamePlusTestPattern, 0x11, "32 C0 38 05 ?? ?? ?? ??" },
    { partOneNewGamePlusButtonPattern, -1, nullptr },
    { partOneLoadSucceededPattern, 0x1F, "B8 FF FF FF FF" },
    { partOneNewGameStepPattern, 0, "48 89 5C 24 10" },
    { partOneLoadedHidingPattern, 0x07, "C6 83 95 0A 00 00 01" },
    { partOneModifiersTestPattern, -1, nullptr },
    { partOneSlotPickedPattern, 0x0F, "48 8B 06 48 8B CE" },
    { partOneListClosedPattern, 0x09, "48 8B 06 48 8B CE" },
    { partOneRecordWriterPattern, -1, nullptr },
};

static const SavePlace partTwoSavePlaces[savePlaceCount] = {
    { displayNumberPattern, 0, "8D 41 01 83 F9 13" },
    { partTwoLookupEndPattern, 0x18, "48 8B BC 24 80 04 00 00" },
    { partTwoPageListPattern, 0, "48 89 5C 24 08" },
    { partTwoFillPattern, 0, "48 89 5C 24 08" },
    { partTwoRowCountPattern, 0, "40 53 48 83 EC 20" },
    { rowFilePattern, 4, "3B 91 60 85 00 00" },
    { rowDataPattern, 0, "48 89 5C 24 18" },
    { partTwoRowNamePattern, 0, "48 83 EC 28 4D 8B C8" },
    { partTwoRowDeletePattern, 0, "48 89 5C 24 10" },
    { partTwoRowDetailsPattern, 0, "48 89 5C 24 20" },
    { partTwoSavingEnteredPattern, 0, "40 56 48 83 EC 50" },
    { partTwoLoadingEnteredPattern, 0, "48 89 5C 24 10" },
    { partTwoNewSaveNamedPattern, 0, "48 89 5C 24 10" },
    { partTwoPageEventPattern, 0, "48 B8 54 04 3D 2A 31 68 AD A0" },
    { partTwoSaveTickPattern, 0, "48 8B C4 55 53" },
    { partTwoStartExitPattern, 6, "0F B6 C3 48 81 C4 28 01 00 00" },
    { partTwoWorkerStartPattern, 0, "48 89 5C 24 10" },
    { partTwoBackupAutosavePattern, 0, "4C 8B DC 55 57" },
    { partTwoBackupAtOncePattern, 0, "48 89 5C 24 18" },
    { partTwoBackupCountPattern, 0, "83 FF 14 0F 9C C0" },
    { partTwoSuffixTablesPattern, -1, nullptr },
    { partTwoSyncConditionPattern, -1, nullptr },
    { partTwoSavedataPattern, -1, nullptr },
    { partTwoGamedataPattern, -1, nullptr },
    { recordGetterPattern, -1, nullptr },
    { paramsCallPattern, -1, nullptr },
    { partTwoNewGamePlusPressPattern, 0, "48 B8 A9 86 E1 E4 53 4E 94 33" },
    { partTwoNewGamePlusTestPattern, 0x4F, "80 3D ?? ?? ?? ?? 00" },
    { partTwoNewGamePlusButtonPattern, -1, nullptr },
    { partTwoLoadSucceededPattern, 0x0A, "41 8B D5 48 8D 0D ?? ?? ?? ??" },
    { partTwoNewGameStepPattern, 0, "48 89 5C 24 18" },
    { partTwoLoadedHidingPattern, 0x5B, "48 8B CF 48 83 C4 20" },
    { partTwoModifiersTestPattern, -1, nullptr },
    { partTwoSlotPickedPattern, 0x12, "48 8B 07 48 8B CF" },
    { partTwoListClosedPattern, 0x09, "48 8B 07 48 8B CF" },
    { partTwoRecordWriterPattern, -1, nullptr },
};

#define AGAIN_PART_ONE_LOOKUP_CALL   0x0127AF8Au
#define AGAIN_PART_TWO_LOOKUP_CALL   0x0033BF89u
#define AGAIN_LOOKUP_END_MOST        0x200
#define AGAIN_PART_ONE_LOOKUP_RETURN 0x468
#define AGAIN_PART_TWO_LOOKUP_RETURN 0x478

static const LookupCaller partOneLookupCallers[] = {
    { 0x00684D32u, AGAIN_RULE_FILTER },     { 0x00684342u, AGAIN_RULE_SEARCH },
    { 0x0068427Bu, AGAIN_RULE_SEARCH },     { 0x00684295u, AGAIN_RULE_SEARCH },
    { 0x0067D62Du, AGAIN_RULE_PRESS },      { 0x0067D782u, AGAIN_RULE_PRESS },
    { 0x0273493Au, AGAIN_RULE_ROW },        { 0x006816A2u, AGAIN_RULE_CHOOSER },
    { 0x0127B121u, AGAIN_RULE_LIVE },       { 0x0127B18Cu, AGAIN_RULE_LIVE },
    { 0x0127AF8Fu, AGAIN_RULE_LIVE },       { 0x00680EDEu, AGAIN_RULE_NEWSAVE },
    { 0x00680916u, AGAIN_RULE_DECISION_A }, { 0x00680982u, AGAIN_RULE_DECISION_B },
    { 0x0067D245u, AGAIN_RULE_FIXED },      { 0x0067FDCBu, AGAIN_RULE_FIXED },
    { 0x0067FDEAu, AGAIN_RULE_FIXED },      { 0x006800DBu, AGAIN_RULE_FIXED },
    { 0x0068035Eu, AGAIN_RULE_FIXED },      { 0x0127B9A7u, AGAIN_RULE_FIXED },
    { 0x0127BCBFu, AGAIN_RULE_FIXED },      { 0x027359DCu, AGAIN_RULE_FIXED },
    { 0x02735FC1u, AGAIN_RULE_FIXED },
};

static const LookupCaller partTwoLookupCallers[] = {
    { 0x01E38FF4u, AGAIN_RULE_FILTER },     { 0x01E3854Au, AGAIN_RULE_SEARCH },
    { 0x01E435E1u, AGAIN_RULE_PRESS },      { 0x01E43730u, AGAIN_RULE_PRESS },
    { 0x020F08A9u, AGAIN_RULE_ROW },        { 0x01E35430u, AGAIN_RULE_CHOOSER },
    { 0x0033C238u, AGAIN_RULE_LIVE },       { 0x0033C274u, AGAIN_RULE_LIVE },
    { 0x0033BF8Eu, AGAIN_RULE_LIVE },       { 0x01E34C62u, AGAIN_RULE_NEWSAVE },
    { 0x01E34649u, AGAIN_RULE_DECISION_A }, { 0x01E3485Bu, AGAIN_RULE_DECISION_A },
    { 0x01E346DDu, AGAIN_RULE_DECISION_B }, { 0x0033C9B9u, AGAIN_RULE_FIXED },
    { 0x0033CCF6u, AGAIN_RULE_FIXED },      { 0x01E33A0Cu, AGAIN_RULE_FIXED },
    { 0x01E33A27u, AGAIN_RULE_FIXED },      { 0x01E33A8Eu, AGAIN_RULE_FIXED },
    { 0x01E33AACu, AGAIN_RULE_FIXED },      { 0x01E33D85u, AGAIN_RULE_FIXED },
    { 0x01E34031u, AGAIN_RULE_FIXED },      { 0x01E431AEu, AGAIN_RULE_FIXED },
    { 0x020F1735u, AGAIN_RULE_FIXED },      { 0x020F1D0Du, AGAIN_RULE_FIXED },
};

#define AGAIN_PART_ONE_LEFT_BEHIND_TABLE  0x00
#define AGAIN_PART_ONE_MAIN_TABLE         0x0A
#define AGAIN_PART_ONE_LEFT_BEHIND_VALUE  0x23
#define AGAIN_PART_ONE_DEBUG_FOLDERS      0x4A
#define AGAIN_PART_TWO_MAIN_TABLE         0x0B
#define AGAIN_PART_TWO_DEBUG_FOLDERS_BACK 0x82
#define AGAIN_STORY_TABLE_BYTES           0xB0
static const char* const leftBehindValueCode = "3B 0D ?? ?? ?? ??";
static const char* const debugFoldersCode = "80 3D ?? ?? ?? ?? 00";

#define AGAIN_PART_ONE_ROW_STORY_CALL 0x1F1
#define AGAIN_PART_TWO_ROW_STORY_CALL 0x17C
static const char* const storyGetterCode = "8B 05 ?? ?? ?? ?? 89 01 48 8B C1 C3";

#define AGAIN_PART_ONE_FILLER_CALL        0x80
#define AGAIN_PART_ONE_FILLER_CALL_SECOND 0x1B3
#define AGAIN_PART_TWO_FILLER_CALL        0x88
#define AGAIN_PART_TWO_FILLER_CALL_SECOND 0x18A

#define AGAIN_PART_ONE_SYNC_REQUEST_CALL 0x17B
#define AGAIN_PART_TWO_SYNC_REQUEST_CALL 0x18B

#define AGAIN_SYNC_CONDITION_GETTER        0x03
#define AGAIN_SYNC_CONDITION_GETTER_SECOND 0x18
#define AGAIN_SYNC_CONDITION_FIRST         0x10
#define AGAIN_SYNC_CONDITION_SECOND        0x25

#define AGAIN_PART_ONE_START_EXIT  0x34C
#define AGAIN_PART_TWO_START_EXIT  0x409

#define AGAIN_EVENT_TESTS   0x0F
#define AGAIN_EVENT_DEFAULT 0x1E
static const char* const partOneEventTestsCode =
    "33 C0 66 3B 82 30 01 00 00 48 8D 42 30 7C 07 48 8D 05 ?? ?? ?? ?? 48 B9 76 4A C0 6A "
    "24 92 99 07 48 39 08 75 08";
static const char* const partTwoEventTestsCode =
    "33 C0 66 3B 82 28 01 00 00 48 8D 42 28 7C 07 48 8D 05 ?? ?? ?? ?? 48 B9 76 4A C0 6A "
    "24 92 99 07 48 39 08 75 08";

#define AGAIN_PART_ONE_DIALOG_GETTER 0x0067D4E0u
#define AGAIN_PART_TWO_DIALOG_GETTER 0x01E43480u
#define AGAIN_DIALOG_STATUS_READ     0x03
static const char* const dialogGetterCode = "66 90 90 48 8B 05 ?? ?? ?? ?? C3";

#define AGAIN_PART_ONE_SAVEDATA_TEXT   0x03
#define AGAIN_PART_ONE_SAVEDATA_FORMAT 0x0A
#define AGAIN_PART_TWO_SAVEDATA_TEXT   0x00
#define AGAIN_PART_TWO_SAVEDATA_FORMAT 0x07
static const char usrDataPathFormat[] = "%s/%s/USR-DATA";

#define AGAIN_GAMEDATA_PLACES    3
#define AGAIN_GAMEDATA_ROOT      0x00
#define AGAIN_GAMEDATA_USER_TEST 0x07
#define AGAIN_GAMEDATA_GETTER    0x10
#define AGAIN_GAMEDATA_PART      0x15
#define AGAIN_GAMEDATA_USER      0x21
#define AGAIN_GAMEDATA_FORMAT    0x30
#define AGAIN_GAMEDATA_ROOT_TEXT 0x08
static const char* const gamedataGetterCode = "48 8D 41 08 C3";
static const char gamedataPart[] = "gamedata";
static const char gamedataPathFormat[] = "%s/%s/%s";

#define AGAIN_RECORD_HOLDER           0x0A
#define AGAIN_PART_ONE_RECORD_VIRTUAL 0x01E38480u
#define AGAIN_PART_ONE_RECORD_STATE   0x04
#define AGAIN_PART_ONE_RECORD_OBJECT  0x52
static const char* const partOneRecordVirtualCode =
    "48 83 EC 28 4C 8B 1D ?? ?? ?? ?? 45 33 D2 4C 8B CA";
static const char* const partOneRecordObjectCode = "48 8B 0D ?? ?? ?? ?? 48 81 C1";

static const char* const partOneStartSignature =
    "bool __cdecl SaveManager::Start(enum SaveManager::Mode,class Story,enum "
    "SaveSlot,unsigned int,enum SaveManager::CreateType,int,bool,class "
    "StringId64,bool,enum NewGamePlusMode,bool)";
static const char* const partTwoStartSignature =
    "bool __cdecl SaveManager::Start(enum SaveManager::Mode,class Story,enum "
    "SaveSlot,struct SaveManager::StartInfo,bool)";


static uint64_t placeBefore(const ParsedPattern* pattern, int back) {
    const uint64_t at = onlyPlace(pattern);
    return at ? at - (uint64_t)back : 0;
}

static uint64_t callTarget(uint64_t at) {
    unsigned char opening = 0;
    if (!at || !readGameBytes(at, &opening, 1) || opening != 0xE8) return 0;
    const uint64_t target = ripTarget(at, 1, 5);
    return inCode(target) ? target : 0;
}

static uint64_t checkedCall(uint64_t base, int codeAt, const char* code, int call) {
    return base && codeMatches(base + (uint64_t)codeAt, code)
         ? callTarget(base + (uint64_t)call) : 0;
}

struct HookPlace {
    const char*        name;
    uint64_t           at;
    LoaderHookCallback callback;
    void*              user;
};

static const char* hookRefused(const HookPlace* hooks, int count) {
    for (int i = 0; i < count; ++i)
        if (hooks[i].at
            && !loaderHookAddress(hooks[i].name, hooks[i].at, hooks[i].callback, hooks[i].user))
            return hooks[i].name;
    return nullptr;
}

static int placeHooks(const HookPlace* hooks, int count, const char* off) {
    const char* refused = hookRefused(hooks, count);
    if (refused) writeLog("%s, since the loader refused the hook %s", off, refused);
    return !refused;
}

struct ConversionSites {
    uint64_t choice;
    uint64_t indexed;
    uint64_t stepEight;
    uint64_t stepEightWay;
    uint64_t create;
    uint64_t restore;
    uint64_t start;
    int      nodeRegister;
    int      rowRegister;
    void   (*startCallback)(void*, void*);
};

static int hookConversion(const ConversionSites* s, char* why, size_t room) {
    const HookPlace hooks[] = {
        { "IWouldDoItAllOverAgain_Choice", s->choice, choiceMade,
          (void*)(intptr_t)s->rowRegister },
        { "IWouldDoItAllOverAgain_ChapterIndexed", s->indexed, chapterIndexed, nullptr },
        { "IWouldDoItAllOverAgain_StepEight", s->stepEight, stepEightReached, nullptr },
        { "IWouldDoItAllOverAgain_StepEightChapterWay", s->stepEightWay,
          stepEightChapterWay, nullptr },
        { "IWouldDoItAllOverAgain_ChapterSelectCreated", s->create,
          chapterSelectCreated, (void*)(intptr_t)s->nodeRegister },
        { "IWouldDoItAllOverAgain_NewSaveStarting", s->start, s->startCallback, nullptr },
        { "IWouldDoItAllOverAgain_RestorePointStored", s->restore, restorePointStored,
          nullptr },
    };
    const char* refused = hookRefused(hooks, (int)_countof(hooks));
    if (refused) {
        formatInto(why, room, "the loader refused the hook %s", refused);
        return 0;
    }
    InterlockedExchange(&global_conversionHooked, 1);
    return 1;
}

static uint64_t modeReadAt(uint64_t site) {
    return site && codeMatches(site, modeReadCode)
         ? ripTarget(site, 2, AGAIN_MODE_READ_BYTES) : 0;
}

static int sameModePlace(uint64_t known, const uint64_t* sites, int count) {
    for (int i = 0; i < count; ++i) {
        const uint64_t at = modeReadAt(sites[i]);
        if (at && at != known) return 0;
    }
    return 1;
}

static int hookLoadout(uint64_t populate, uint64_t builder) {
    if (!populate
        || !loaderHookAddress("IWouldDoItAllOverAgain_LoadoutChosen", populate,
                              loadoutChosen, nullptr)) {
        writeLog("encounters and cinematics chosen go on with the story with their "
                 "chapter's weapons and items, since %s",
                 populate ? "the loader refused the hook "
                            "IWouldDoItAllOverAgain_LoadoutChosen"
                          : "the game's choice of the player's loadout was not "
                            "found as expected");
        return 0;
    }
    if (builder && loaderHookAddress("IWouldDoItAllOverAgain_InventorySetBuilding",
                                     builder, inventorySetBuilding, nullptr)) {
        InterlockedExchange(&global_cinematicLoadouts, 1);
        return 1;
    }
    writeLog("cinematics chosen go on with the story with their chapter's weapons "
             "and items, since %s",
             builder ? "the loader refused the hook "
                       "IWouldDoItAllOverAgain_InventorySetBuilding"
                     : "the game's building of the player's inventory was not "
                       "found as expected");
    return 1;
}

static int findQuestions(const ParsedPattern* encounter,
                         const ParsedPattern* cinematic) {
    const ParsedPattern* found[AGAIN_QUESTIONS] = { encounter, cinematic };
    uint64_t constructor[AGAIN_QUESTIONS] = {}, mode[AGAIN_QUESTIONS] = {};
    for (int q = 0; q < AGAIN_QUESTIONS; ++q) {
        const uint64_t at = onlyPlace(found[q]);
        uint64_t id = 0;
        if (!at || !readGameBytes(at + AGAIN_QUESTION_ID, &id, sizeof(id))
            || id != idOfName(questionName[q]))
            return 0;
        const uint64_t code = ripTarget(at + AGAIN_QUESTION_CODE, 3, 7);
        const uint64_t native = ripTarget(at + AGAIN_QUESTION_NATIVE, 3, 7);
        constructor[q] = ripTarget(at + AGAIN_QUESTION_CONSTRUCTOR, 1, 5);
        if (!codeMatches(code, questionFunctionCode[q]) || !inData(native)
            || ripTarget(at + AGAIN_QUESTION_REGISTRAR, 3, 7) != native
            || !codeMatches(constructor[q], nativeConstructorCode))
            return 0;
        mode[q] = ripTarget(code + AGAIN_QUESTION_MODE_READ, 2, 7);
        global_questionNative[q] = native;
        global_questionCode[q] = (LONG64)code;
    }
    global_questionTable = ripTarget(constructor[0], 3, 7);
    return constructor[0] == constructor[1] && mode[0] == mode[1]
        && inData(mode[0]) && inData(global_questionTable);
}

struct StartAnswerSites {
    int      questions;
    uint64_t before;
    uint64_t after;
    uint64_t restart;
    uint64_t encounterRestart;
    uint64_t commit;
};

static void hookStartAnswers(const StartAnswerSites* s) {
    const char* const lost = "encounters and cinematics chosen with their own "
                             "start point start without the levels their task's "
                             "start script loads for the game's own select";
    if (!s->questions || !s->before || !s->after) {
        writeLog("%s, since %s", lost,
                 !s->questions ? "the game's is-encounter-select? and "
                                 "is-cinematic-select? were not found as expected"
                               : "the game's call of a task's start script was not "
                                 "found as expected");
        return;
    }
    if (!loaderHookAddress("IWouldDoItAllOverAgain_StartScriptCalled", s->after,
                           startScriptCalled, nullptr)
        || !loaderHookAddress("IWouldDoItAllOverAgain_StartScriptCalling", s->before,
                              startScriptCalling, nullptr)) {
        writeLog("%s, since the loader refused a hook on the game's call of a "
                 "task's start script", lost);
        return;
    }
    InterlockedExchange(&global_startAnswers, 1);
    if (!s->commit
        || !loaderHookAddress("IWouldDoItAllOverAgain_CheckpointCommitting",
                              s->commit, checkpointCommitting, nullptr)) {
        writeLog("after a restart, %s, since %s", lost,
                 !s->commit ? "the game's checkpoint commit was not found as expected"
                            : "the loader refused a hook on the game's checkpoint "
                              "commit");
        return;
    }
    const uint64_t site[] = { s->restart, s->encounterRestart };
    const char* const hook[] = { "IWouldDoItAllOverAgain_CheckpointRestarting",
                                 "IWouldDoItAllOverAgain_EncounterRestarting" };
    const char* const restart[] = { "Restart Checkpoint", "encounter restart" };
    for (int r = 0; r < 2; ++r)
        if (!site[r] || !loaderHookAddress(hook[r], site[r], checkpointRestarting, nullptr))
            writeLog("after the game's %s, %s, since %s", restart[r], lost,
                     !site[r] ? "it was not found as expected"
                              : "the loader refused a hook on it");
}

struct SaveHook {
    int                place;
    const char*        name;
    LoaderHookCallback callback;
    int                user;
};

static const SaveHook savesHooks[] = {
    { savePlaceDisplayNumber, "IWouldDoItAllOverAgain_DisplayNumberAsked",
      displayNumberAsked, 0 },
    { savePlaceLookupEnd, "IWouldDoItAllOverAgain_LookupAnswered", lookupAnswered, 0 },
    { savePlacePageList, "IWouldDoItAllOverAgain_PageListAsked", pageListAsked, 0 },
    { savePlaceFill, "IWouldDoItAllOverAgain_RowsFilling", rowsFilling, 0 },
    { savePlaceRowCount, "IWouldDoItAllOverAgain_RowCountAsked", rowCountAsked, 0 },
    { savePlaceRowFile, "IWouldDoItAllOverAgain_RowFileAsked", rowFileAsked, 0 },
    { savePlaceRowData, "IWouldDoItAllOverAgain_RowDataAsked", rowDataAsked, 0 },
    { savePlaceRowName, "IWouldDoItAllOverAgain_RowNameAsked", rowNameAsked, 0 },
    { savePlaceRowDelete, "IWouldDoItAllOverAgain_RowDeleteAsked", rowDeleteAsked, 0 },
    { savePlaceRowDetails, "IWouldDoItAllOverAgain_RowDetailsAsked", rowDetailsAsked, 0 },
    { savePlaceSavingEntered, "IWouldDoItAllOverAgain_SavingEntered", savingEntered, 0 },
    { savePlaceLoadingEntered, "IWouldDoItAllOverAgain_LoadingEntered", loadingEntered, 0 },
    { savePlaceNewSaveNamed, "IWouldDoItAllOverAgain_NewSaveNamed", newSaveNamed, 0 },
    { savePlacePageEvent, "IWouldDoItAllOverAgain_PageEventArrived", pageEventArrived, 0 },
    { savePlaceTick, "IWouldDoItAllOverAgain_SaveTick", saveTick, 0 },
    { savePlaceStartExit, "IWouldDoItAllOverAgain_SaveStartReturned", saveStartReturned, 0 },
    { savePlaceWorkerStart, "IWouldDoItAllOverAgain_WorkerStarted", workerStarted, 0 },
};

static const SaveHook backupHooks[] = {
    { savePlaceBackupAfterAutosave, "IWouldDoItAllOverAgain_BackupDecidingAfterAutosave",
      backupDeciding, AGAIN_BACKUP_AFTER_AUTOSAVE },
    { savePlaceBackupAtOnce, "IWouldDoItAllOverAgain_BackupDecidingAtOnce",
      backupDeciding, AGAIN_BACKUP_AT_ONCE },
    { savePlaceBackupCount, "IWouldDoItAllOverAgain_BackupCountChecked",
      backupCountChecked, 0 },
};

static int isBackupPlace(int place) {
    return place == savePlaceBackupAfterAutosave || place == savePlaceBackupAtOnce
        || place == savePlaceBackupCount || place == savePlaceRecordGetter;
}

static int isNewGamePlusPlace(int place) {
    return place == savePlaceNewGamePlusPress || place == savePlaceNewGamePlusTest
        || place == savePlaceNewGamePlusButton || place == savePlaceLoadSucceeded
        || place == savePlaceNewGameStep || place == savePlaceLoadedHiding
        || place == savePlaceModifiersTest || place == savePlaceSlotPicked
        || place == savePlaceListClosed || place == savePlaceRecordWriter;
}

static uint64_t savesLookupEntry(void) {
    return callTarget(global_moduleBase + (global_game == AGAIN_GAME_PART_TWO
                                           ? AGAIN_PART_TWO_LOOKUP_CALL
                                           : AGAIN_PART_ONE_LOOKUP_CALL));
}

static int textHeld(uint64_t at, const char* text, size_t length) {
    char held[64];
    return length <= sizeof(held) && readMemory(at, held, length)
        && memcmp(held, text, length) == 0;
}

static int pageWritable(uint64_t at) {
    MEMORY_BASIC_INFORMATION info;
    const DWORD writing = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE
                        | PAGE_EXECUTE_WRITECOPY;
    return VirtualQuery((const void*)(uintptr_t)at, &info, sizeof(info)) == sizeof(info)
        && info.State == MEM_COMMIT && (info.Protect & writing)
        && !(info.Protect & PAGE_GUARD);
}

static void gameSuffixOf(int story, int entry, char* out) {
    if (entry < AGAIN_NUMBERED)
        formatInto(out, AGAIN_SUFFIX_BYTES, "%02d",
                   (story ? AGAIN_SECOND_NUMBERED_SUFFIX : 0) + entry);
    else if (entry == AGAIN_AUTOSAVE_ENTRY)
        formatInto(out, AGAIN_SUFFIX_BYTES, "%s", story ? "5A" : "0A");
    else
        formatInto(out, AGAIN_SUFFIX_BYTES, "%s", "0P");
}

static int readSuffixTables(const uint64_t* tables) {
    for (int s = 0; s < AGAIN_STORIES; ++s) {
        const uint64_t table = tables[s];
        const uint64_t last = table + 8ull * AGAIN_TABLE_ENTRIES - 1;
        if (!table || !inData(table) || !inData(last) || !pageWritable(table)
            || !pageWritable(last))
            return 0;
        global_suffixTable[s] = table;
        for (int j = 0; j < AGAIN_TABLE_ENTRIES; ++j) {
            char expected[AGAIN_SUFFIX_BYTES];
            gameSuffixOf(s, j, expected);
            uint64_t pointer = 0;
            if (!readQword(table + 8ull * (unsigned)j, &pointer)
                || !textHeld(pointer, expected, strlen(expected) + 1))
                return 0;
            global_gamePointer[s][j] = pointer;
            memcpy(global_gameSuffix[s][j], expected, sizeof(expected));
        }
    }
    return 1;
}

static int callersAsKnown(const CallSearch* calls, const LookupCaller* known, int count) {
    if (calls->count != count) return 0;
    for (int i = 0; i < count; ++i) {
        int seen = 0;
        for (int c = 0; c < calls->count; ++c)
            if (calls->call[c] + AGAIN_CALL_BYTES - global_moduleBase == known[i].back)
                ++seen;
        if (seen != 1) return 0;
    }
    return 1;
}

static int pageCallersAsKnown(const PageListCallers* callers, uint64_t request) {
    for (int i = 0; i < callers->selectingCount; ++i)
        if (callTarget(global_moduleBase + callers->selecting[i] - AGAIN_CALL_BYTES) != request)
            return 0;
    return callTarget(global_moduleBase + callers->deleting - AGAIN_CALL_BYTES) == request;
}

static int findGamedataBuilder(const ParsedPattern* builder) {
    if (builder->count != AGAIN_GAMEDATA_PLACES) return 0;
    uint64_t root = 0, user = 0, getter = 0;
    for (int i = 0; i < AGAIN_GAMEDATA_PLACES; ++i) {
        const uint64_t at = builder->place[i];
        const uint64_t oneRoot = ripTarget(at + AGAIN_GAMEDATA_ROOT, 3, 7);
        const uint64_t oneUser = ripTarget(at + AGAIN_GAMEDATA_USER_TEST, 2, 7);
        const uint64_t oneGetter = callTarget(at + AGAIN_GAMEDATA_GETTER);
        if (!inData(oneRoot) || !inData(oneUser)
            || ripTarget(at + AGAIN_GAMEDATA_USER, 3, 7) != oneUser
            || !codeMatches(oneGetter, gamedataGetterCode)
            || !textHeld(ripTarget(at + AGAIN_GAMEDATA_PART, 3, 7), gamedataPart,
                         sizeof(gamedataPart))
            || !textHeld(ripTarget(at + AGAIN_GAMEDATA_FORMAT, 3, 7), gamedataPathFormat,
                         sizeof(gamedataPathFormat))
            || (i && (oneRoot != root || oneUser != user || oneGetter != getter)))
            return 0;
        root = oneRoot;
        user = oneUser;
        getter = oneGetter;
    }
    global_gamedataRootTextAt = root + AGAIN_GAMEDATA_ROOT_TEXT;
    global_gamedataUserAt = user;
    return 1;
}

static void installBackups(const uint64_t* place, const uint64_t* site) {
    const char* const off = "automatic backups stay within saves 1 to 20, as the "
                            "game makes them";
    char missed[512];
    missed[0] = 0;
    for (const SaveHook& hook : backupHooks)
        if (!site[hook.place]) addToList(missed, sizeof(missed), savePlaceName[hook.place]);
    const uint64_t getter = place[savePlaceRecordGetter];
    global_recordHolderAt = getter ? ripTarget(getter + AGAIN_RECORD_HOLDER, 3, 7) : 0;
    int recordFound = inData(global_recordHolderAt);
    if (recordFound && global_game == AGAIN_GAME_PART_ONE) {
        const uint64_t record = global_moduleBase + AGAIN_PART_ONE_RECORD_VIRTUAL;
        if (codeMatches(record, partOneRecordVirtualCode)
            && codeMatches(record + AGAIN_PART_ONE_RECORD_OBJECT, partOneRecordObjectCode)) {
            global_recordVirtual = record;
            global_recordReadAt[0] = ripTarget(record + AGAIN_PART_ONE_RECORD_STATE, 3, 7);
            global_recordReadAt[1] = ripTarget(record + AGAIN_PART_ONE_RECORD_OBJECT, 3, 7);
        }
        recordFound = global_recordVirtual && inData(global_recordReadAt[0])
                   && inData(global_recordReadAt[1]);
    }
    if (!recordFound) addToList(missed, sizeof(missed), savePlaceName[savePlaceRecordGetter]);
    if (missed[0]) {
        writeLog("%s, since %s were not found as expected", off, missed);
        return;
    }
    for (const SaveHook& hook : backupHooks)
        if (!loaderHookAddress(hook.name, site[hook.place], hook.callback,
                               (void*)(intptr_t)hook.user)) {
            writeLog("%s, since the loader refused the hook %s", off, hook.name);
            return;
        }
    InterlockedExchange(&global_backupsPlaced, 1);
}

static int recordNamed(uint64_t record, const char* name) {
    uint64_t id = 0;
    return inData(record) && readQword(record + AGAIN_STATE_RECORD_ID, &id)
        && id == idOfName(name);
}

static int stateChangeTo(uint64_t change, const char* name, const char* goToStateCode) {
    return codeMatches(change, stateChangeCode) && recordNamed(ripTarget(change, 3, 7), name)
        && codeMatches(ripTarget(change + AGAIN_STATE_CHANGE_JUMP, 1, 5), goToStateCode);
}

static uint64_t gameInfoTableOf(uint64_t getter) {
    return codeMatches(getter, gameTableGetterCode)
         ? ripTarget(getter + AGAIN_GAME_INFO_TABLE_READ, 3, 7) : 0;
}

static uint64_t gameInfoPlaceOf(const NewGamePlusLayout* layout, uint64_t step, uint64_t test) {
    if (!step || !test) return 0;
    if (global_game == AGAIN_GAME_PART_TWO) {
        const uint64_t getter = callTarget(step + layout->gameInfoAt);
        return callTarget(test + layout->testGameInfoAt) == getter ? gameInfoTableOf(getter) : 0;
    }
    const uint64_t pointer = ripTarget(step + layout->gameInfoAt, 3, 7);
    return ripTarget(test + layout->testGameInfoAt, 3, 7) == pointer ? pointer : 0;
}

static int selectSaveFound(const NewGamePlusLayout* layout, const uint64_t* site,
                           uint64_t selecting) {
    const uint64_t closed = site[savePlaceListClosed];
    const uint64_t test = closed ? closed - layout->listClosedTestBack : 0;
    return site[savePlaceSlotPicked] && closed
        && codeMatches(selecting, layout->selectingChangeCode)
        && stateChangeTo(selecting + AGAIN_KIND_STORE_BYTES, selectingStateName,
                         layout->goToStateCode)
        && codeMatches(test, layout->listClosedTestCode)
        && ripTarget(test + AGAIN_LIST_CLOSED_JUMP, 2, 6) == closed;
}

static void installSelectSave(const NewGamePlusLayout* layout, const uint64_t* site) {
    const char* const off = "SELECT SAVE is not offered in the New Game Plus box";
    const uint64_t selecting = global_moduleBase + layout->selectingChange;
    if (!selectSaveFound(layout, site, selecting)) {
        writeLog("%s, since the game's save list for a load was not found as expected", off);
        return;
    }
    global_selectingChange = selecting;
    if (!loaderHookAddress("IWouldDoItAllOverAgain_SlotPicked", site[savePlaceSlotPicked],
                           slotPicked, nullptr)
        || !loaderHookAddress("IWouldDoItAllOverAgain_SaveListClosed", site[savePlaceListClosed],
                              saveListClosed, nullptr)) {
        writeLog("%s, since the loader refused a hook on the game's save list", off);
        return;
    }
    InterlockedExchange(&global_selectSavePlaced, 1);
}

static void installAnySave(const NewGamePlusLayout* layout, uint64_t writer) {
    const uint64_t table = writer ? ripTarget(writer + layout->recordTableAt,
                                              AGAIN_WRITER_DISPLACEMENT, AGAIN_WRITER_LOAD_BYTES)
                                  : 0;
    const uint64_t gameplay = writer ? ripTarget(writer + layout->recordGameplayAt,
                                                 AGAIN_WRITER_DISPLACEMENT,
                                                 layout->recordGameplayEnd)
                                     : 0;
    if (!inData(table) || table != recordStoreAt()
        || gameplay != global_gameSaveAt + AGAIN_CHECKPOINT_GAMEPLAY) {
        writeLog("New Game Plus from any save is not offered, since %s was not found as expected",
                 savePlaceName[savePlaceRecordWriter]);
        return;
    }
    global_recordWriter = writer;
    InterlockedExchange(&global_anySavePlaced, 1);
}

static void installNewGamePlus(const uint64_t* place, const uint64_t* site, uint64_t start) {
    const int two = global_game == AGAIN_GAME_PART_TWO;
    const NewGamePlusLayout* layout = global_newGamePlusLayout;
    const char* const off = "New Game Plus from the last completed save is not offered";
    char missed[512];
    missed[0] = 0;
    uint64_t id = 0;
    const uint64_t press = site[savePlaceNewGamePlusPress];
    if (!press || !readGameBytes(press + AGAIN_PRESS_ID_AT, &id, sizeof(id))
        || id != idOfName(newGamePlusButtonName))
        addToList(missed, sizeof(missed), savePlaceName[savePlaceNewGamePlusPress]);
    const uint64_t test = place[savePlaceNewGamePlusTest];
    const uint64_t mainStory = test && !two ? ripTarget(test, 3, 7) : 0;
    if (!test || !site[savePlaceNewGamePlusTest] || (!two && !inData(mainStory)))
        addToList(missed, sizeof(missed), savePlaceName[savePlaceNewGamePlusTest]);
    const uint64_t button = place[savePlaceNewGamePlusButton];
    if (!button || !test || callTarget(button + layout->buttonCallAt) != test)
        addToList(missed, sizeof(missed), savePlaceName[savePlaceNewGamePlusButton]);
    const uint64_t loaded = site[savePlaceLoadSucceeded];
    if (!loaded
        || (two && ripTarget(loaded + AGAIN_PART_TWO_MANAGER_READ, 3, 7) != global_saveManager))
        addToList(missed, sizeof(missed), savePlaceName[savePlaceLoadSucceeded]);
    if (!start
        || callTarget(global_moduleBase + layout->completionReturn - AGAIN_CALL_BYTES) != start)
        addToList(missed, sizeof(missed), "the backup after a completed game");
    if (!codeMatches(global_moduleBase + layout->stateTest, layout->stateTestCode))
        addToList(missed, sizeof(missed), "the test of RootGame's state");
    const uint64_t loading = global_moduleBase + layout->loadingChange;
    if (!stateChangeTo(loading, loadingStateName, layout->goToStateCode))
        addToList(missed, sizeof(missed), "the step to the game's load");
    const uint64_t saving = global_moduleBase + layout->savingChange;
    if (!codeMatches(saving, layout->savingChangeCode)
        || !stateChangeTo(saving + AGAIN_KIND_STORE_BYTES, savingStateName,
                          layout->goToStateCode))
        addToList(missed, sizeof(missed), "the step to the backup before a load");
    const uint64_t backupRoom = global_moduleBase + layout->backupRoomTest;
    if (!codeMatches(backupRoom, layout->backupRoomCode))
        addToList(missed, sizeof(missed), "the test of room for a backup");
    const uint64_t idleRecord = global_moduleBase + layout->idleRecord;
    if (!recordNamed(idleRecord, idleStateName))
        addToList(missed, sizeof(missed), "RootGame's waiting state");
    const uint64_t pictureReturn = global_moduleBase + layout->pictureReturn;
    if (!test || callTarget(pictureReturn - AGAIN_CALL_BYTES) != test)
        addToList(missed, sizeof(missed), "the New Game Plus button's picture");
    const uint64_t step = site[savePlaceNewGameStep];
    if (!step) addToList(missed, sizeof(missed), savePlaceName[savePlaceNewGameStep]);
    const uint64_t hiding = site[savePlaceLoadedHiding];
    const uint64_t hidingReturn = layout->hidingReturn
                                ? global_moduleBase + layout->hidingReturn : 0;
    if (!hiding || !codeMatches(hiding - AGAIN_RECORD_LOAD_BYTES, stateRecordCode)
        || !recordNamed(ripTarget(hiding - AGAIN_RECORD_LOAD_BYTES, 3, 7), hidingStateName)
        || (hidingReturn
            && callTarget(hidingReturn - AGAIN_CALL_BYTES) != place[savePlaceLoadedHiding]))
        addToList(missed, sizeof(missed), savePlaceName[savePlaceLoadedHiding]);
    const uint64_t gameInfoAt = gameInfoPlaceOf(layout, place[savePlaceNewGameStep],
                                                place[savePlaceModifiersTest]);
    if (!inData(gameInfoAt) || (global_gameInfoAt && global_gameInfoAt != gameInfoAt))
        addToList(missed, sizeof(missed), "the game's record of the pages' choices");
    if (!global_newGamePlusPath[0] || !global_modFolderPath[0])
        addToList(missed, sizeof(missed), "the mod's folder");
    if (missed[0]) {
        writeLog("%s, since %s were not found as expected", off, missed);
        return;
    }
    global_newGamePlusId = id;
    global_idleId = idOfName(idleStateName);
    global_offerTest = test;
    global_mainStoryAt = mainStory;
    global_buttonReturn = button + layout->buttonCallAt + AGAIN_CALL_BYTES;
    global_completionReturn = global_moduleBase + layout->completionReturn;
    global_pictureReturn = pictureReturn;
    global_hidingReturn = hidingReturn;
    global_newGameStep = place[savePlaceNewGameStep];
    global_loadingChange = loading;
    global_savingChange = saving;
    global_backupRoomTest = backupRoom;
    global_idleRecord = idleRecord;
    global_gameInfoAt = gameInfoAt;
    readOfferFile();
    const HookPlace hooks[] = {
        { "IWouldDoItAllOverAgain_LoadSucceeded", loaded, loadSucceeded, nullptr },
        { "IWouldDoItAllOverAgain_NewGamePlusButtonAsked", site[savePlaceNewGamePlusTest],
          newGamePlusButtonAsked, nullptr },
        { "IWouldDoItAllOverAgain_NewGamePlusPressed", press, newGamePlusPressed, nullptr },
        { "IWouldDoItAllOverAgain_NewGameStepped", step, newGameStepped, nullptr },
        { "IWouldDoItAllOverAgain_LoadedHiding", hiding, loadedHiding, nullptr },
    };
    if (!placeHooks(hooks, (int)_countof(hooks), off)) return;
    installAnySave(layout, place[savePlaceRecordWriter]);
    InterlockedExchange(&global_newGamePlusPlaced, 1);
    installSelectSave(layout, site);
}

static uint64_t savedataTextOf(uint64_t savedata) {
    const int two = global_game == AGAIN_GAME_PART_TWO;
    const uint64_t savedataText = savedata
        ? ripTarget(savedata + (two ? AGAIN_PART_TWO_SAVEDATA_TEXT : AGAIN_PART_ONE_SAVEDATA_TEXT),
                    3, 7)
        : 0;
    const uint64_t savedataFormat = savedata
        ? ripTarget(savedata + (two ? AGAIN_PART_TWO_SAVEDATA_FORMAT
                                    : AGAIN_PART_ONE_SAVEDATA_FORMAT), 3, 7)
        : 0;
    return inData(savedataText)
        && textHeld(savedataFormat, usrDataPathFormat, sizeof(usrDataPathFormat))
         ? savedataText : 0;
}

static void installSaves(const ParsedPattern* found, const CallSearch* lookupCalls) {
    const int two = global_game == AGAIN_GAME_PART_TWO;
    const char* const off = "saves 21 to 50 are not offered and the game's own save "
                            "page stands";
    if (loaderGameTimeDateStamp() != (two ? AGAIN_PART_TWO_STAMP : AGAIN_PART_ONE_STAMP)) {
        writeLog("%s, since this build of the game is not the one the mod knows", off);
        return;
    }
    const SavePlace* places = two ? partTwoSavePlaces : partOneSavePlaces;
    const SaveLayout* layout = two ? &partTwoSaveLayout : &partOneSaveLayout;
    uint64_t place[savePlaceCount] = {};
    uint64_t site[savePlaceCount] = {};
    char missed[1024];
    missed[0] = 0;
    for (int i = 0; i < savePlaceCount; ++i) {
        const SavePlace* one = &places[i];
        if (!one->pattern || i == savePlaceGamedata) continue;
        place[i] = onlyPlace(&found[i]);
        if (one->siteAt >= 0 && place[i]) {
            ParsedPattern moved;
            const uint64_t at = place[i] + (uint64_t)one->siteAt;
            if (parsePattern(one->moved, &moved) && siteUsable(at, one->moved, moved.length))
                site[i] = at;
        }
        if (!isBackupPlace(i) && !isNewGamePlusPlace(i)
            && !(one->siteAt >= 0 ? site[i] : place[i]))
            addToList(missed, sizeof(missed), savePlaceName[i]);
    }

    global_saveLayout = layout;
    global_saveManager = global_moduleBase + layout->manager;
    global_lookup = lookupCalls->target;
    global_lookupReturnAt = two ? AGAIN_PART_TWO_LOOKUP_RETURN : AGAIN_PART_ONE_LOOKUP_RETURN;
    global_lookupNameRegister = two ? LOADER_REGISTER_R15 : LOADER_REGISTER_RBP;
    global_lookupCallers = two ? partTwoLookupCallers : partOneLookupCallers;
    global_lookupCallerCount = two
        ? (int)(sizeof(partTwoLookupCallers) / sizeof(partTwoLookupCallers[0]))
        : (int)(sizeof(partOneLookupCallers) / sizeof(partOneLookupCallers[0]));
    const uint64_t lookupEnd = site[savePlaceLookupEnd];
    if (!global_lookup
        || (lookupEnd && (lookupEnd <= global_lookup
                          || lookupEnd - global_lookup >= AGAIN_LOOKUP_END_MOST)))
        addToList(missed, sizeof(missed), "the save folder lookup");
    else if (!callersAsKnown(lookupCalls, global_lookupCallers, global_lookupCallerCount))
        addToList(missed, sizeof(missed), "the save folder lookup's calls");
    global_pageListCallers = two ? &partTwoPageListCallers : &partOnePageListCallers;
    if (place[savePlacePageList]
        && !pageCallersAsKnown(global_pageListCallers, place[savePlacePageList]))
        addToList(missed, sizeof(missed), "the save page's list requests");
    const uint64_t suffix = place[savePlaceSuffixTables];
    uint64_t tables[AGAIN_STORIES] = {};
    if (suffix && two) {
        uint32_t displacement = 0;
        if (readGameBytes(suffix + AGAIN_PART_TWO_MAIN_TABLE, &displacement,
                          sizeof(displacement))) {
            tables[0] = global_moduleBase + displacement;
            tables[1] = tables[0] + AGAIN_STORY_TABLE_BYTES;
        }
        const uint64_t lookupPlace = place[savePlaceLookupEnd];
        const uint64_t debug = lookupPlace ? lookupPlace - AGAIN_PART_TWO_DEBUG_FOLDERS_BACK : 0;
        if (codeMatches(debug, debugFoldersCode)) global_debugFoldersAt = ripTarget(debug, 2, 7);
    } else if (suffix && suffix > global_lookup && suffix < lookupEnd) {
        tables[0] = ripTarget(suffix + AGAIN_PART_ONE_MAIN_TABLE, 3, 7);
        tables[1] = ripTarget(suffix + AGAIN_PART_ONE_LEFT_BEHIND_TABLE, 3, 7);
        if (codeMatches(suffix + AGAIN_PART_ONE_LEFT_BEHIND_VALUE, leftBehindValueCode))
            global_leftBehindValueAt = ripTarget(suffix + AGAIN_PART_ONE_LEFT_BEHIND_VALUE, 2, 6);
        if (codeMatches(suffix + AGAIN_PART_ONE_DEBUG_FOLDERS, debugFoldersCode))
            global_debugFoldersAt = ripTarget(suffix + AGAIN_PART_ONE_DEBUG_FOLDERS, 2, 7);
    }
    unsigned char debugFolders = 1;
    if (suffix
        && (!readSuffixTables(tables) || !inData(global_debugFoldersAt)
            || !readByte(global_debugFoldersAt, &debugFolders) || debugFolders
            || (!two && !inData(global_leftBehindValueAt))))
        addToList(missed, sizeof(missed), savePlaceName[savePlaceSuffixTables]);
    for (int s = 0; s < AGAIN_STORIES; ++s)
        for (int i = 0; i < AGAIN_EXTRAS; ++i)
            formatInto(global_extraSuffix[s][i], AGAIN_SUFFIX_BYTES, "%d",
                       AGAIN_EXTRA_SUFFIX * (s + 1) + i);

    const uint64_t rowData = place[savePlaceRowData];
    const uint64_t storyGetter = rowData
        ? callTarget(rowData + (two ? AGAIN_PART_TWO_ROW_STORY_CALL
                                    : AGAIN_PART_ONE_ROW_STORY_CALL))
        : 0;
    if (codeMatches(storyGetter, storyGetterCode))
        global_saveStoryNowAt = ripTarget(storyGetter, 2, 6);
    if (!inData(global_saveStoryNowAt)) addToList(missed, sizeof(missed), "the story now");
    const uint64_t fill = place[savePlaceFill];
    const uint64_t filler = fill
        ? callTarget(fill + (two ? AGAIN_PART_TWO_FILLER_CALL : AGAIN_PART_ONE_FILLER_CALL))
        : 0;
    if (filler
        && callTarget(fill + (two ? AGAIN_PART_TWO_FILLER_CALL_SECOND
                                  : AGAIN_PART_ONE_FILLER_CALL_SECOND)) == filler)
        global_rowFiller = filler;
    else
        addToList(missed, sizeof(missed), "the save list's row filler");
    const uint64_t tick = place[savePlaceTick];
    global_syncRequest = tick
        ? callTarget(tick + (two ? AGAIN_PART_TWO_SYNC_REQUEST_CALL
                                 : AGAIN_PART_ONE_SYNC_REQUEST_CALL))
        : 0;
    if (!global_syncRequest) addToList(missed, sizeof(missed), "the sync request");
    const uint64_t condition = place[savePlaceSyncCondition];
    const uint64_t rootGetter = condition
        ? callTarget(condition + AGAIN_SYNC_CONDITION_GETTER) : 0;
    uint32_t test[2] = {};
    if (rootGetter
        && callTarget(condition + AGAIN_SYNC_CONDITION_GETTER_SECOND) == rootGetter
        && readGameBytes(condition + AGAIN_SYNC_CONDITION_FIRST, &test[0], sizeof(test[0]))
        && readGameBytes(condition + AGAIN_SYNC_CONDITION_SECOND, &test[1], sizeof(test[1]))
        && test[0] < 0x1000 && test[1] < 0x1000 && !(test[0] & 7) && !(test[1] & 7)) {
        global_rootGameGetter = rootGetter;
        global_syncTestSlot[0] = test[0];
        global_syncTestSlot[1] = test[1];
    } else if (condition) {
        addToList(missed, sizeof(missed), savePlaceName[savePlaceSyncCondition]);
    }
    const char* const startSignature = two ? partTwoStartSignature : partOneStartSignature;
    const uint64_t start = loaderFindFunction("SaveManager::Start", startSignature);
    if (!start || (site[savePlaceStartExit]
                   && site[savePlaceStartExit]
                          != start + (two ? AGAIN_PART_TWO_START_EXIT : AGAIN_PART_ONE_START_EXIT)))
        addToList(missed, sizeof(missed), "SaveManager::Start");
    const uint64_t dialog = global_moduleBase + (two ? AGAIN_PART_TWO_DIALOG_GETTER
                                                     : AGAIN_PART_ONE_DIALOG_GETTER);
    if (codeMatches(dialog, dialogGetterCode))
        global_dialogStatusAt = ripTarget(dialog + AGAIN_DIALOG_STATUS_READ, 3, 7);
    if (!inData(global_dialogStatusAt))
        addToList(missed, sizeof(missed), "the save dialog's status");
    const uint64_t thunk = place[savePlacePageEvent];
    if (codeMatches(thunk + AGAIN_EVENT_TESTS, two ? partTwoEventTestsCode
                                                   : partOneEventTestsCode))
        global_eventDefaultAt = ripTarget(thunk + AGAIN_EVENT_DEFAULT, 3, 7);
    if (thunk && !inData(global_eventDefaultAt))
        addToList(missed, sizeof(missed), savePlaceName[savePlacePageEvent]);
    global_eventCountAt = two ? AGAIN_PART_TWO_EVENT_COUNT : AGAIN_PART_ONE_EVENT_COUNT;
    global_eventParametersAt = two ? AGAIN_PART_TWO_EVENT_PARAMETERS
                                   : AGAIN_PART_ONE_EVENT_PARAMETERS;
    global_itemClickedId = idOfName(itemClickedName);
    global_savePageId = idOfName(savePageName);
    global_ignoredEvent[0] = idOfName(updateEventName);
    global_rowCountEntry = place[savePlaceRowCount];
    global_rowFileEntry = place[savePlaceRowFile];
    global_rowDataEntry = place[savePlaceRowData];
    global_displayNumber = place[savePlaceDisplayNumber];
    const uint64_t params = place[savePlaceParamsCall];
    if (params && global_displayNumber && callTarget(params) == global_displayNumber)
        global_paramsReturn = params + AGAIN_CALL_BYTES;
    else if (params)
        addToList(missed, sizeof(missed), savePlaceName[savePlaceParamsCall]);
    const uint64_t savedata = place[savePlaceSavedata];
    if (!global_savedataTextAt) global_savedataTextAt = savedataTextOf(savedata);
    if (!global_savedataTextAt && savedata)
        addToList(missed, sizeof(missed), savePlaceName[savePlaceSavedata]);
    if (two && !findGamedataBuilder(&found[savePlaceGamedata]))
        addToList(missed, sizeof(missed), savePlaceName[savePlaceGamedata]);
    if (missed[0]) {
        writeLog("%s, since %s were not found as expected", off, missed);
        return;
    }
    global_rowViews = (uint8_t*)VirtualAlloc(
        nullptr, (size_t)AGAIN_VIEW_SETS * AGAIN_VIEWS_PER_SET * layout->objectBytes,
        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!global_rowViews) {
        writeLog("%s, since there was no memory for the save list's rows", off);
        return;
    }

    for (const SaveHook& hook : savesHooks)
        if (!loaderHookAddress(hook.name, site[hook.place], hook.callback,
                               (void*)(intptr_t)hook.user)) {
            writeLog("%s, since the loader refused the hook %s", off, hook.name);
            return;
        }
    if (!loaderHookFunction("SaveManager::Start", startSignature, saveStarted, nullptr)) {
        writeLog("%s, since the loader refused the hook on SaveManager::Start", off);
        return;
    }
    static const uint8_t jumpIfBelow[1] = { 0x76 };
    static const uint8_t jump[1] = { 0xEB };
    if (!loaderPatch((void*)(uintptr_t)(global_displayNumber + AGAIN_DISPLAY_TEST), jump,
                     1, jumpIfBelow)) {
        writeLog("%s, since the loader refused to change the test in the game's "
                 "display number (another plugin, such as the Dev Toolkit with "
                 "testSlotPage, may have changed it)", off);
        return;
    }
    InterlockedExchange(&global_displayPatched, 1);
    installBackups(place, site);
    InterlockedExchange(&global_savesPlaced, 1);
    installNewGamePlus(place, site, start);
}

#define AGAIN_SNAPSHOT_PARTS          5
#define AGAIN_SNAPSHOT_GAMEPLAY       0
#define AGAIN_SNAPSHOT_TASK_STATES    3
#define AGAIN_SNAPSHOT_STATISTICS     4
#define AGAIN_SNAPSHOT_COPIES_WRITTEN 2
#define AGAIN_SNAPSHOT_KEPT_BYTES     0x10u
#define AGAIN_SNAPSHOT_SLOTS          4
#define AGAIN_SNAPSHOT_FORMAT         1u
#define AGAIN_SNAPSHOT_PACKED_MOST    (1024u * 1024u)
#define AGAIN_SNAPSHOT_WAIT_MOST      5000u
#define AGAIN_SNAPSHOT_WAIT_STEP      10u
#define AGAIN_SNAPSHOT_ENTRIES_MOST   ((uint32_t)(3 * AGAIN_LIST_MOST))
#define AGAIN_SELECT_LISTS            3
#define AGAIN_DIFFICULTIES            6
#define AGAIN_DIFFICULTY_CUSTOM       6u
#define AGAIN_NEW_GAME_PLUS_MOST      3
#define AGAIN_NEW_GAME_PLUS_CLASSIC      1
#define AGAIN_NEW_GAME_PLUS_FULL_LOADOUT 2
#define AGAIN_PART_TWO_NEW_GAME_PLUS     1u
#define AGAIN_SNAPSHOT_SETS           (AGAIN_STORIES * AGAIN_NEW_GAME_PLUS_MOST * AGAIN_DIFFICULTIES)
#define AGAIN_SELECTION_NONE          0xFFFFFFFFu
#define AGAIN_SELECTION_ENCOUNTERS    1u
#define AGAIN_COPIES                  3
#define AGAIN_CHECKPOINT_POINTERS     7
#define AGAIN_COMMIT_RETURNS_MOST     3
#define AGAIN_PART_TWO_SECOND_STAMP   0x687DFAA4u
#define AGAIN_RECORD_SETS             3
#define AGAIN_RECORD_BLOCKS           2
#define AGAIN_PAIRED_SET              2
#define AGAIN_FLASHBACK_SET           1
#define AGAIN_PENDING_PARTS           6

#define AGAIN_SET_FITS        0
#define AGAIN_SET_OTHER_BUILD 1
#define AGAIN_SET_UNREADABLE  2
#define AGAIN_SET_MISSING     3
#define AGAIN_SET_FOUND       4

#define AGAIN_PART_ONE_POPULATE_MODE          0x22
#define AGAIN_PART_ONE_POPULATE_CHECKPOINT    0x74
#define AGAIN_PART_ONE_POPULATE_AFTER_CODE    0x80
#define AGAIN_PART_ONE_POPULATE_AFTER_BUILD   0x87
#define AGAIN_PART_ONE_POPULATE_GAMEPLAY      0x8C
#define AGAIN_PART_ONE_POPULATE_BUILD_CALL    0x7B
#define AGAIN_PART_ONE_POPULATE_COPY_CALL     0x93
#define AGAIN_PART_ONE_BUILD_RECORD           0x10
#define AGAIN_PART_ONE_BUILD_COPY_ONE         0x1F
#define AGAIN_PART_ONE_BUILD_GAMEPLAY         0x26
#define AGAIN_PART_ONE_BUILD_FILL_CALL        0x2A
#define AGAIN_PART_ONE_BUILD_COPY_ZERO        0x48
#define AGAIN_PART_ONE_BUILD_COPY_CALL        0x4F
#define AGAIN_PART_ONE_COMMIT_STATISTICS      0x07
#define AGAIN_PART_ONE_COMMIT_STORY           0x18
#define AGAIN_PART_ONE_COMMIT_DECISION        0x2F
#define AGAIN_PART_ONE_COMMIT_END_SITE        0x34
#define AGAIN_PART_ONE_DECISION_GETTER        0x11
#define AGAIN_PART_ONE_COMMIT_RETURN_AT       0xB8
#define AGAIN_PART_ONE_COMMIT_FROM_ENTRY      0x5FD
#define AGAIN_PART_ONE_TASK_START_CALL        0x08
#define AGAIN_PART_ONE_TASK_START_CALL_SECOND 0x1A
#define AGAIN_PART_ONE_JOIN_SITE              0x29
#define AGAIN_PART_ONE_JOIN_TASKS_CODE        0x8A
#define AGAIN_PART_ONE_JOIN_TASKS_READ        0x86
#define AGAIN_PART_ONE_JOIN_RESET_CALL        0x7F
#define AGAIN_PART_ONE_JOIN_RESET_CALL_SECOND 0x68
#define AGAIN_PART_ONE_JOIN_RESTORE_CALL      0x23
#define AGAIN_PART_ONE_JOIN_GAMEPLAY_READ     0x1B

#define AGAIN_PART_TWO_COMMIT_INFO_CALL       0x08
#define AGAIN_PART_TWO_COMMIT_TASKS_READ      0x25
#define AGAIN_PART_TWO_COMMIT_STATISTICS_READ 0x3B
#define AGAIN_PART_TWO_COMMIT_END_SITE        0x47
#define AGAIN_PART_TWO_COMMIT_STORY_CALL      0x4C
#define AGAIN_PART_TWO_COMMIT_RETURN_AT       0xC8
#define AGAIN_PART_TWO_PARTS_FIRST_READ       0x0A
#define AGAIN_PART_TWO_PARTS_READ_STRIDE      9
#define AGAIN_PART_TWO_PARTS_FROM_COMMIT      0x71
#define AGAIN_PART_TWO_COPY_STATISTICS_READ   0x0E
#define AGAIN_PART_TWO_COPY_END_SITE          0x27
#define AGAIN_PART_TWO_SLOT_ONE_CALL          0x0B
#define AGAIN_PART_TWO_SLOT_ZERO_CALL         0x09
#define AGAIN_PART_TWO_REQUEST_CALL           0x0D
#define AGAIN_PART_TWO_GATE_SKIP              0x0F
#define AGAIN_PART_TWO_GATE_SKIP_BYTE         0x0D
#define AGAIN_PART_TWO_GATE_TEST              0x10
#define AGAIN_PART_TWO_GATE_PASSED            0x1D
#define AGAIN_PART_TWO_GATE_FROM_BUILDER_MOST 0x400
#define AGAIN_PART_TWO_BUILDER_CHARACTER_STORE 3
#define AGAIN_PART_TWO_BUILDER_CHARACTER       0x04
#define AGAIN_PART_ONE_RESET_ITEM_CHOICE_CALL  0x54
#define AGAIN_PART_ONE_RESET_MELEE_CALL        0x5C
#define AGAIN_PART_ONE_RESET_UPGRADE_CALL      0x9B
#define AGAIN_PART_ONE_BUILDER_SET_HELD        0x5A
#define AGAIN_PART_ONE_BUILDER_UPGRADE_PAIR    0x1E4
#define AGAIN_PART_ONE_BUILDER_UPGRADE_LIST    0x1FB
#define AGAIN_PART_ONE_CREATE_MODE             0x32
#define AGAIN_PART_ONE_CREATE_MODE_STORE       0x3E
#define AGAIN_PART_TWO_RESET_SETS_CODE         0x40
#define AGAIN_PART_TWO_RESET_SET_CALL          0x43
#define AGAIN_PART_TWO_RESET_ITEM_CHOICE_CALL  0x4B
#define AGAIN_PART_TWO_RESET_MELEE_CALL        0x53
#define AGAIN_PART_TWO_RESET_UPGRADE_CALL      0x93
#define AGAIN_PART_TWO_RESET_LISTS_CODE        0x98
#define AGAIN_PART_TWO_GATE_NOT_ENCOUNTERS     0x17
#define AGAIN_PART_TWO_CREATE_MODE             0x18
#define AGAIN_PART_TWO_CREATE_MODE_STORE       0x25
#define AGAIN_PART_TWO_RESET_CALLS_CODE        0x6C
#define AGAIN_PART_TWO_RESET_TASKS_READ        0x68
#define AGAIN_PART_TWO_RESET_CALL              0x61
#define AGAIN_PART_TWO_RESET_TASKS_READ_SECOND 0x5C
#define AGAIN_PART_TWO_RESET_SECOND_COPY       0x55
#define AGAIN_PART_TWO_RESET_CALL_SECOND       0x4A
#define AGAIN_PART_TWO_TASK_RESET_COUNT        0x37
#define AGAIN_PART_TWO_TASK_STATES_COUNT       0xAA00u
#define AGAIN_PART_TWO_TASK_STATES_MOST        1280u
#define AGAIN_TASK_STATE_BYTES                 0x18u
#define AGAIN_TASK_STATE_STATUS                0x8u
#define AGAIN_TASK_STATUS_ACTIVE               3u
#define AGAIN_TASK_STATUS_COMPLETED            4u
#define AGAIN_PART_TWO_TAKE_SITE               0x3A
#define AGAIN_PART_TWO_TAKE_CALL               0x40
#define AGAIN_PART_TWO_POPULATE_NODE_AGAIN     0x63
#define AGAIN_PART_TWO_POPULATE_BUILD_CALL     0x76
#define AGAIN_PART_TWO_POPULATE_SPAWN_CODE     0x7B
#define AGAIN_PART_TWO_POPULATE_RECORD         0x80
#define AGAIN_PART_TWO_POPULATE_GAMEPLAY       0x87
#define AGAIN_PART_TWO_POPULATE_SPAWN          0x8E
#define AGAIN_PART_TWO_POPULATE_COPY_CALL      0x93
#define AGAIN_PART_TWO_BUILD_COPY_CALL         0x52
#define AGAIN_PART_ONE_TRIM_CALL               0x07
#define AGAIN_PART_ONE_POPULATE_NODE_AGAIN     0x5D
#define AGAIN_PART_ONE_NEW_GAME_PLUS_STRIDES      0x1E
#define AGAIN_PART_ONE_NEW_GAME_PLUS_CODE         0x0C
#define AGAIN_PART_ONE_NEW_GAME_PLUS_MAIN_CHOICE  0x16
#define AGAIN_PART_ONE_NEW_GAME_PLUS_MAIN_MELEE   0x25
#define AGAIN_PART_ONE_NEW_GAME_PLUS_OTHER_CHOICE 0x46
#define AGAIN_PART_ONE_NEW_GAME_PLUS_OTHER_MELEE  0x55
#define AGAIN_PART_TWO_NEW_GAME_PLUS_MAIN_CHOICE  0x35
#define AGAIN_PART_TWO_NEW_GAME_PLUS_MAIN_MELEE   0x44
#define AGAIN_PART_TWO_NEW_GAME_PLUS_OTHER_SET    0x4E
#define AGAIN_PART_TWO_NEW_GAME_PLUS_OTHER_CHOICE 0x5D
#define AGAIN_PART_TWO_NEW_GAME_PLUS_OTHER_MELEE  0x6C
#define AGAIN_PART_ONE_SILENCER_CODE              0x68
#define AGAIN_PART_ONE_SILENCER_CALL              0x77
#define AGAIN_PART_TWO_SILENCER_ITEM_CALL         0x26
#define AGAIN_PART_TWO_SILENCER_CODE              0x71
#define AGAIN_PART_TWO_SILENCER_CALL              0x86

static const char* const partOneCommitEndPattern =
    "48 69 CE 08 5F 00 00 48 03 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8D 4C 24 44 E8 ?? ?? ?? ?? 48 "
    "8B D0 E8 ?? ?? ?? ?? 83 FD 02 74 0A B2 01 49 8B CD E8 ?? ?? ?? ?? 48 8B 44 24 68 90 48 87 38";
static const char* const partOneTaskStartCommitPattern =
    "45 3B EF 75 12 45 8B C7 E8 ?? ?? ?? ?? 41 8B D7 E8 ?? ?? ?? ?? EB 08 45 33 C0 E8 ?? ?? ?? ??";
static const char* const partOneCreateJoinPattern =
    "4C 8B 46 48 8B 0E E8 ?? ?? ?? ?? 49 8B D5 48 8B 05 ?? ?? ?? ?? 48 8B 4E 40 48 89 8C 10 38 "
    "61 00 00 48 03 D3 48 3B D7 7C E5 48 8B 45 A0 90 49 8B CD 48 87 08";
static const char* const partOneRecordResetPattern =
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 56 41 57 48 83 EC 20 48 8B D9 C7 41 04 "
    "E8 03 00 00";
static const char* const partOneCommitEndCode = "48 8B 44 24 68";
static const char* const partOneCreateJoinCode = "48 8B 45 A0 90";
static const char* const partOneJoinTasksCode = "48 8B 56 40 48 8B 0D";
static const char* const partOneCommitEntryCode =
    "48 89 5C 24 10 55 56 57 41 54 41 55 41 56 41 57 48 81 EC 80 00 00 00";
static const char* const partOneAfterBuildCode =
    "49 69 D7 F0 20 00 00 48 8D 4C 24 60 48 03 15";
static const char* const partOneAfterBuildSiteCode = "48 8D 4C 24 60";
static const char* const partOneBuildRecordCode = "48 69 D8";
static const char* const partOneBuildCopyOneCode = "48 8D 8B";
static const char* const partOneBuildGameplayCode = "48 03 4F";
static const char* const partOneBuildCopyZeroCode = "48 8D 91";
static const char* const autosaveDecisionCode =
    "48 89 5C 24 08 57 48 83 EC 20 48 8B F9 33 D2 33 C9 E8";

static const char* const partTwoCommitEndPattern =
    "41 FF C5 33 D2 8D 4A 01 E8 ?? ?? ?? ?? 48 8B C8 E8 ?? ?? ?? ?? 44 3B E8 0F 82 ?? ?? ?? ?? "
    "48 69 CD 08 AA 00 00 48 03 0D ?? ?? ?? ?? 49 8B D7 E8 ?? ?? ?? ?? 48 69 CD 08 67 00 00 48 "
    "03 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8D 4C 24 58 E8 ?? ?? ?? ?? 8B 15 ?? ?? ?? ?? 39 10 75";
static const char* const partTwoCheckpointPartsPattern =
    "45 33 ED 48 8D 2D ?? ?? ?? ?? 4C 39 2D ?? ?? ?? ?? 74 ?? 4C 39 2D ?? ?? ?? ?? 74 ?? 4C 39 "
    "2D ?? ?? ?? ?? 74 ?? 4C 39 2D ?? ?? ?? ?? 74 ?? 4C 39 2D ?? ?? ?? ?? 74 ?? 4C 39 2D ?? ?? "
    "?? ?? 74 ?? 4C 39 2D ?? ?? ?? ?? 75";
static const char* const partTwoCopyEndPattern =
    "48 69 D3 08 67 00 00 48 69 CF 08 67 00 00 48 03 15 ?? ?? ?? ?? 41 B8 08 67 00 00 48 03 0D "
    "?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8B 5C 24 40 48 8B 74 24 48 48 83 C4 30 5F C3";
static const char* const partTwoUpgradeGatePattern =
    "84 DB 74 0C 84 C0 75 08 38 05 ?? ?? ?? ?? 74 0D 83 3D ?? ?? ?? ?? 01 0F 85 ?? ?? ?? ?? 48 "
    "83 7F 40 00 0F 84 ?? ?? ?? ?? 48 83 BF 88 00 00 00 00 0F 84";
static const char* const partTwoSlotOneCommitCallPattern =
    "48 8B CB 41 3B F6 75 ?? 45 8B C6 E8 ?? ?? ?? ?? 45 33 C0 41 8B D6 48 8D 0D ?? ?? ?? ?? E8";
static const char* const partTwoSlotZeroCommitCallPattern =
    "41 22 C6 88 45 C8 45 33 C0 E8 ?? ?? ?? ?? 48 8B CF E8";
static const char* const partTwoRequestCommitCallPattern =
    "4C 8D 4D DF 45 8B C5 48 8B D3 49 8B CE E8 ?? ?? ?? ?? 41 83 FD 01 75";
static const char* const partTwoCommitEndCode = "48 8D 4C 24 58";
static const char* const partTwoCopyEndCode = "48 8B 5C 24 40";
static const char* const partTwoGateTestCode = "83 3D ?? ?? ?? ?? 01";
static const char* const partTwoGatePassedCode = "48 83 7F 40 00";
static const char* const partTwoRecordResetPattern =
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 56 41 57 48 83 EC 20 48 8B D9 C7 01 "
    "E8 03 00 00 48 8D B9 98 14 00 00 41 BF 03 00 00 00 48 8D B1 18 18 00 00 48 8D A9 A0 14 00 "
    "00 4C 8D 71 40";
static const char* const partTwoBuilderCharacterCode = "89 55 04";
static const char* const partOneSetHeldCode = "41 8B C4 41 8A BC 2E";
static const char* const partOneUpgradePairCode =
    "41 8B C4 41 83 FC 02 48 8B D3 41 0F 44 C5 48 98 48 69 C8";
static const char* const partOneUpgradeListCode = "48 81 C1";
static const char* const partOneCreateModeCode = "83 7E 0C FF 75 09 8B 87";
static const char* const partTwoRecordSetsCode =
    "49 8B CE E8 ?? ?? ?? ?? 48 8B CD E8 ?? ?? ?? ?? 48 8B CE E8 ?? ?? ?? ?? 49 81 C6 C8 06 00 00 "
    "C6 07 00 48 81 C5 28 01 00 00 48 8D 7F 01 48 83 C6 60 49 83 EF 01 75 C9 48 8D BB 40 1E 00 00 "
    "48 8D B3 38 1B 00 00 48 8D AB 38 19 00 00 45 8D 77 02 48 8B CD E8 ?? ?? ?? ??";
static const char* const partTwoRecordListsCode =
    "C5 F1 EF C9 C5 F9 EF C0 C5 FC 11 06 C5 FC 11 4E 20 C5 FC 11 4E 40 C5 FC 11 4E 60 44 89 BF "
    "F8 FD FF FF 48 8D 8F 00 FE FF FF 33 D2 41 B8 00 02 00 00 C5 F8 77 E8 ?? ?? ?? ?? 48 81 C5 00 "
    "01 00 00 44 89 3F 4C 89 7F 08 48 8D B6 80 00 00 00 4C 89 7F 10 48 8D BF 20 02 00 00 49 83 EE "
    "01 75 99";
static const char* const partTwoPendingPairCode =
    "33 C0 41 83 FC 02 41 0F 45 C4 48 98 48 69 C8 20 02 00 00 49 8D 9E 38 1C 00 00";
static const char* const partTwoCreateModeCode = "83 7E 0C FF 75 ?? 41 8B 87";
static const char* const createModeStoreCode = "89 46 0C";
static const char* const partTwoResetCallsCode =
    "48 8B 56 40 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 81 C1 ?? ?? ?? ?? "
    "48 8B 56 40 E8";
static const char* const secondCopyCode = "48 81 C1";
static const char* const partTwoTaskResetEntryCode =
    "48 89 5C 24 10 57 48 83 EC 30 48 8B F9 48 8B DA";
static const char* const taskResetCountCode = "66 89 97";
static const char* const partTwoTakeCode = "48 8B 56 48 8B 0E";
static const char* const partTwoChapterTaskPattern =
    "48 8B 47 28 48 89 46 40 48 8D 54 24 ?? 48 8B CF E8 ?? ?? ?? ?? 48 8B 00 48 89 46 48 4C 39 76 "
    "10";
#define AGAIN_PART_TWO_CHAPTER_TASK_CALL 0x10
static const char* const partTwoStartRecordIdCode =
    "48 89 5C 24 08 57 48 83 EC 20 8B 05 ?? ?? ?? ?? 48 8B F9 48 8D 4C 24 40 89 44 24 40 48 8B DA "
    "E8 ?? ?? ?? ?? 4C 63 00 45 85 C0 7E ?? 48 8B 57 28 33 C9 48 8B 40 08 48 39 50 18";
static const char* const partTwoSpawnCode =
    "B3 01 48 63 C5 48 69 D0 ?? ?? ?? ?? 48 03 15 ?? ?? ?? ?? 48 8D 4C 24 50 E8";
static const char* const recordStrideCode = "48 69 D0";
static const char* const partTwoSpawnSiteCode = "48 8D 4C 24 50";
static const char* const partOneNodeAgainCode = "4C 8B 8E";
static const char* const partTwoNodeAgainCode = "4D 8B 8E";
static const char* const partOneTrimCallPattern =
    "85 FF 75 28 41 8B D7 E8 ?? ?? ?? ?? 48 8D 8B A0 14 00 00 48 03 CD E8";
static const char* const partOneTrimEntryCode =
    "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 41 54 41 55 41 56 41 57 48 81 EC 00 07 00 "
    "00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 F0 06 00 00 48 89 4C 24 28 48 8B F1 83 FA 02 "
    "0F 85";
static const char* const partOneNewGamePlusStridesCode =
    "8B D7 48 8D 4B 40 48 69 C2 C8 06 00 00 48 69 EA 28 01 00 00 44 8B F7 48 03 C8 49 C1 E6 07";
static const char* const partOneNewGamePlusResetCode =
    "48 8D 8B A0 14 00 00 48 03 CD E8 ?? ?? ?? ?? 48 8D 8B 18 18 00 00 49 03 CE E8 ?? ?? ?? ?? EB "
    "2E 33 D2 C6 06 00 41 B8 C8 06 00 00 E8 ?? ?? ?? ?? 48 8D 8B A0 14 00 00 48 03 CD E8 ?? ?? ?? "
    "?? 48 8D 8B 18 18 00 00 49 03 CE E8";
static const char* const partOneMainMeleeResetCode =
    "48 83 C1 18 B8 04 00 00 00 48 83 21 00 48 8D 49 20 48 83 E8 01 75 F2 C3";
static const char* const partTwoNewGamePlusResetPattern =
    "8B D7 48 69 C2 C8 06 00 00 49 8D 8E 08 E7 FF FF 48 03 C8 4C 69 FA 28 01 00 00 4C 8D 24 52 "
    "49 C1 E4 05 85 FF 75 25 E8 ?? ?? ?? ?? 49 8D 8E 68 FB FF FF 49 03 CF E8 ?? ?? ?? ?? 49 8D "
    "8E E0 FE FF FF 49 03 CC E8 ?? ?? ?? ?? EB 26 40 88 2E E8 ?? ?? ?? ?? 49 8D 8E 68 FB FF FF "
    "49 03 CF E8 ?? ?? ?? ?? 49 8D 8E E0 FE FF FF 49 03 CC E8";
static const char* const partTwoMainMeleeResetCode =
    "33 C0 48 89 41 10 48 89 41 28 48 89 41 40 48 89 41 58 C3";
static const char* const partOneSilencerStripCode =
    "48 81 C3 98 19 00 00 BF 02 00 00 00 48 8B CB E8";
static const char* const partTwoSilencerStripCode =
    "FF C7 48 FF C6 83 FF 03 7C ?? 49 8B FE BE 02 00 00 00 48 8B CF E8";
static const char* const partTwoSilencerStripEntryCode =
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8D 59 08 BF 10 00 00 00 48 BE 5A 89 64 47 "
    "3E 30 30 14";
static const char* const partTwoSilencerItemCode =
    "44 8B 81 C0 06 00 00 33 C0 4C 8B D1 45 85 C0 7E ?? 48 8B D1 48 B9 5A 89 64 47 3E 30 30 14";

static const char* const startPointKindWord[AGAIN_SELECT_LISTS] = {
    "chapter", "encounter", "cinematic",
};
static const char* const difficultyName[AGAIN_DIFFICULTIES] = {
    "Very Light", "Light", "Moderate", "Hard", "Survivor", "Grounded",
};
static const char* const difficultyWord[AGAIN_DIFFICULTIES] = {
    "very_light", "light", "moderate", "hard", "survivor", "grounded",
};
static const char* const newGamePlusModeName[AGAIN_NEW_GAME_PLUS_MOST] = {
    "no New Game Plus", "New Game Plus Classic", "New Game Plus Full Loadout",
};
static const char* const newGamePlusModeWord[AGAIN_NEW_GAME_PLUS_MOST] = {
    "no_new_game_plus", "new_game_plus_classic", "new_game_plus_full_loadout",
};
static const char* const mainStoryWord = "main_story";
static const char* const snapshotFilePrefix = "i_would_do_it_all_over_again_checkpoints";
static const char snapshotFileMark[8] = { 'A', 'G', 'A', 'I', 'N', 'S', 'E', 'T' };

struct SnapshotLayout {
    unsigned           partBytes[AGAIN_SNAPSHOT_PARTS];
    unsigned           taskAt;
    unsigned           recordBytes;
    unsigned           difficultyAt;
    unsigned           customAt;
    unsigned           chosenDifficultyAt;
    unsigned           chosenCustomAt;
    unsigned           newGamePlusAt;
    unsigned           newGamePlusModes;
    const char*        secondStoryWord;
};

static const unsigned snapshotPartAt[AGAIN_SNAPSHOT_PARTS] = { 0x10, 0x18, 0x28, 0x38, 0x40 };

static const SnapshotLayout partOneSnapshotLayout = {
    { 0x6850, 0x26930, 0x238, 0x9088, 0x5F08 }, 0x6138, 0x20F0,
    0x409C, 0x474C, 0x40A0, 0x4760, 0x4774, 3, "left_behind",
};

static const SnapshotLayout partTwoSnapshotLayout = {
    { 0x6790, 0x26930, 0x238, 0xAA08, 0x6708 }, 0x6098, 0x2080,
    0x40C4, 0x4810, 0x40C8, 0x4824, 0x4838, 2, "chronological_story",
};

struct RecordLayout {
    unsigned healthAt;
    unsigned startingHealth;
    unsigned setsAt;
    unsigned setBytes;
    unsigned setHeldAt;
    unsigned itemChoicesAt;
    unsigned itemChoiceBytes;
    unsigned meleeWeaponsAt;
    unsigned meleeWeaponBytes;
    unsigned weaponUpgradesAt;
    unsigned weaponUpgradeBytes;
    unsigned skillsAt;
    unsigned skillBytes;
    unsigned pendingAt;
    unsigned pendingBytes;
    unsigned pendingPartAt[AGAIN_PENDING_PARTS];
    unsigned pendingPartBytes[AGAIN_PENDING_PARTS];
};

static const RecordLayout partOneRecordLayout = {
    0x04, 1000, 0x40, 0x6C8, 0x1498, 0x14A0, 0x128, 0x1818, 0x80, 0x1998, 0x108, 0x1BA8, 0x80,
    0x1CA8, 0x220, { 0x000, 0x008, 0x208, 0x210, 0x218, 0x21C }, { 4, 0x200, 4, 8, 4, 4 },
};

static const RecordLayout partTwoRecordLayout = {
    0x00, 1000, 0x40, 0x6C8, 0x1498, 0x14A0, 0x128, 0x1818, 0x60, 0x1938, 0x100, 0x1B38, 0x80,
    0x1C38, 0x220, { 0x000, 0x008, 0x208, 0x210, 0x218, 0x21C }, { 4, 0x200, 4, 8, 4, 4 },
};

struct SnapshotKey {
    int      story;
    int      newGamePlusMode;
    int      difficulty;
    uint64_t task;
    uint64_t startPoint;
};

struct SnapshotSlot {
    volatile LONG  ready;
    int            usable;
    SnapshotKey    key;
    unsigned char* raw;
};

struct LastCommit {
    int slot;
    int allowed;
    int fresh;
};

struct PreparedSnapshot {
    int         ready;
    DWORD       thread;
    uint64_t    request;
    SnapshotKey key;
};

struct ModeKept {
    int      armed;
    DWORD    thread;
    unsigned kept;
};

struct UpgradeGate {
    int      armed;
    int      buying;
    int      owed;
    int      written;
    unsigned pageMode;
    DWORD    thread;
    uint64_t continuePoint;
    uint64_t frame;
    unsigned held;
};

struct SnapshotFileHeader {
    char     mark[8];
    uint32_t format;
    uint32_t game;
    uint32_t stamp;
    uint32_t story;
    uint32_t newGamePlusMode;
    uint32_t difficulty;
    uint32_t partCount;
    uint32_t partBytes[AGAIN_SNAPSHOT_PARTS];
    uint32_t entryCount;
    uint32_t reserved;
};
static_assert(sizeof(SnapshotFileHeader) == 64, "a set file's header is 64 bytes");

struct SnapshotEntryHeader {
    uint64_t task;
    uint64_t startPoint;
    uint64_t checksum;
    FILETIME written;
    uint32_t rawBytes;
    uint32_t packedBytes;
};
static_assert(sizeof(SnapshotEntryHeader) == 40, "an entry's header is 40 bytes");

struct SnapshotSites {
    const SnapshotLayout* layout;
    int                   knownBuild;
    uint64_t              checkpoint;
    uint64_t              gameInfoTable;
    uint64_t              commitEnd;
    uint64_t              copyEnd;
    uint64_t              create;
    uint64_t              write;
    uint64_t              taskStateReset;
    uint64_t              commitReturn[AGAIN_COMMIT_RETURNS_MOST];
    int                   commitReturns;
};

struct UpgradeFixSites {
    uint64_t            gameplayAt;
    uint64_t            restoring;
    uint64_t            gateTest;
    uint64_t            gatePassed;
    uint64_t            inventorySetClear;
    uint64_t            itemChoiceClear;
    uint64_t            meleeWeaponClear;
    uint64_t            weaponUpgradeClear;
    const RecordLayout* recordLayout;
    int                 createGameInfoRegister;
    unsigned            newGamePlusAt;
};

typedef void (*TaskStateReset)(uint64_t copy, uint64_t task);
typedef void (*RecordPartClear)(uint64_t part);

static const SnapshotLayout* global_snapshotLayout = nullptr;
static unsigned          global_snapshotRawBytes = 0;
static uint64_t          global_checkpointObject = 0;
static uint64_t          global_selectionModeAt = 0;
static uint64_t          global_commitReturn[AGAIN_COMMIT_RETURNS_MOST];
static int               global_commitReturns = 0;
static TaskStateReset    global_taskStateReset = nullptr;
static volatile LONG     global_snapshotsOn = 0;
static volatile LONG     global_snapshotTaking = 0;
static volatile LONG     global_snapshotStarts = 0;
static SnapshotSlot      global_snapshotSlot[AGAIN_SNAPSHOT_SLOTS];
static volatile LONG     global_snapshotsIn = 0;
static volatile LONG     global_snapshotsOut = 0;
static HANDLE            global_snapshotWaiting = nullptr;
static SRWLOCK           global_snapshotLock = SRWLOCK_INIT;
static SRWLOCK           global_snapshotFileLock = SRWLOCK_INIT;
static SRWLOCK           global_preparedLock = SRWLOCK_INIT;
static LastCommit        global_lastCommit = { -1, 0, 0 };
static PreparedSnapshot  global_preparedSnapshot = {};
static unsigned char*    global_preparedBuffer = nullptr;
static unsigned char*    global_backupBuffer = nullptr;
static unsigned char*    global_packedBuffer = nullptr;
static unsigned char*    global_carryBuffer = nullptr;
static unsigned char*    global_foundBuffer = nullptr;
static SnapshotKey       global_snapshotLostKey = {};
static volatile LONG     global_snapshotLostHeld = 0;
static volatile LONG     global_snapshotLostReady = 0;
static volatile LONG     global_snapshotKeyUnread = 0;
static volatile LONG     global_snapshotLostLined = 0;
static volatile LONG     global_snapshotKeyLined = 0;
static volatile LONG     global_snapshotCopyLined = 0;
static volatile LONG     global_snapshotSetLined[AGAIN_SNAPSHOT_SETS];
static RecordPartClear   global_inventorySetClear = nullptr;
static RecordPartClear   global_itemChoiceClear = nullptr;
static RecordPartClear   global_meleeWeaponClear = nullptr;
static RecordPartClear   global_weaponUpgradeClear = nullptr;
static const RecordLayout* global_recordLayout = nullptr;
static uint64_t          global_gameplayPartAt = 0;
static volatile LONG     global_upgradeFixPlaced = 0;
static SRWLOCK           global_upgradeLock = SRWLOCK_INIT;
static ModeKept          global_modeKept = {};
static UpgradeGate       global_upgradeGate = {};
static volatile LONG     global_upgradeLateLined = 0;
static volatile LONG     global_playthroughClassic = 0;

#define AGAIN_SET_BYTES          0x6C8
#define AGAIN_SET_ENTRIES_MOST   0x48
#define AGAIN_SET_ENTRY_BYTES    0x18
#define AGAIN_SET_COUNT_AT       0x6C0
#define AGAIN_CHARACTERS         2
#define AGAIN_PLAYER_RECORD_MOST 0x20F0
#define AGAIN_CARRY_KINDS_MOST   (2 * AGAIN_SET_ENTRIES_MOST)
#define AGAIN_CARRIED_NAMES      8
#define AGAIN_TRIM_CARRIED_ONLY  1
#define AGAIN_TRIM_SILENCER_ONLY 2
#define AGAIN_CARRY_NONE         0
#define AGAIN_CARRY_TAKEN        1
#define AGAIN_CARRY_SPAWNING     2

typedef void (*InventoryTrim)(void* set, int mode);

struct CarryKinds {
    int      count;
    uint64_t id[AGAIN_CARRY_KINDS_MOST];
};

struct CarrySites {
    uint64_t            create;
    uint64_t            take;
    uint64_t            write;
    uint64_t            spawn;
    uint64_t            gameplayAt;
    uint64_t            trim;
    unsigned            nodeAt;
    unsigned            newGamePlusAt;
    unsigned            newGamePlusModes;
    int                 gameInfoRegister;
    int                 characterRegister;
    int                 objectRegister;
    int                 recordRegister;
    unsigned            copyBytes;
    unsigned            recordBytes;
    const RecordLayout* recordLayout;
    uint64_t            itemChoiceReset[AGAIN_RECORD_SETS];
    uint64_t            meleeWeaponReset[AGAIN_RECORD_SETS];
    uint64_t            silencerStrip;
    uint64_t            silencerDrop;
};

struct CarryState {
    int           phase;
    DWORD         thread;
    uint64_t      request;
    uint64_t      task;
    int           fullLoadout;
    int           keptWritten;
    int           healthFull;
    int           builtAnew;
    SnapshotKey   key;
    unsigned char held[AGAIN_CHARACTERS][AGAIN_PLAYER_RECORD_MOST];
};

static const char* const carriedItemName[AGAIN_CARRIED_NAMES] = {
    "parts", "player-upgrade-supplements", "upgrade-manual-crafting",
    "upgrade-manual-explosives", "upgrade-manual-hawkeye", "upgrade-manual-stealth",
    "upgrade-manual-stress", "upgrade-manual-weapons",
};
static const char* const partOneCarriedWords =
    "weapon upgrades, skills, parts, supplements, training manuals and tool levels";
static const char* const partTwoCarriedWords =
    "weapon upgrades, skills, parts, supplements and training manuals";

static const int     keptAtStartMost = 32;
static uint64_t      global_keptAtStart[keptAtStartMost];
static volatile LONG global_keptAtStartCount = 0;

static void keepAtStart(uint64_t item) {
    const LONG count = global_keptAtStartCount;
    if (!item || count >= keptAtStartMost) return;
    for (LONG k = 0; k < count; ++k)
        if (global_keptAtStart[k] == item) return;
    global_keptAtStart[count] = item;
    InterlockedIncrement(&global_keptAtStartCount);
}

static int keptAtStart(uint64_t item) {
    const LONG count = global_keptAtStartCount;
    for (LONG k = 0; k < count; ++k)
        if (global_keptAtStart[k] == item) return 1;
    return 0;
}

static CarrySites    global_carrySites = {};
static CarryState    global_carryState = {};
static SRWLOCK       global_carryLock = SRWLOCK_INIT;
static volatile LONG global_carryPlaced = 0;
static volatile LONG global_carryFaulted = 0;
static volatile LONG global_loadoutResetLined = 0;
static volatile LONG global_heldStory = AGAIN_NOT_HANDLED;
static const char*   global_carriedWords = partTwoCarriedWords;
static unsigned char global_carryBackup[AGAIN_SNAPSHOT_COPIES_WRITTEN][AGAIN_CHARACTERS]
                                       [AGAIN_PLAYER_RECORD_MOST];
alignas(16) static unsigned char global_completionCopy[AGAIN_PLAYER_RECORD_MOST];
static RecordPartClear global_unplayedSetClear = nullptr;
static RecordPartClear global_unplayedChoiceClear = nullptr;
static RecordPartClear global_unplayedMeleeClear = nullptr;
static volatile LONG   global_unplayedSetsPlaced = 0;
static volatile LONG   global_unplayedSetsFaulted = 0;
static StartRecordIdGetter global_startRecordIdOf = nullptr;
static uint64_t        global_keptWrittenRequest = 0;
static DWORD           global_keptWrittenThread = 0;

static uint64_t checksumOf(const unsigned char* bytes, size_t length) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < length; ++i) {
        hash ^= (uint64_t)bytes[i];
        hash *= 0x100000001B3ull;
    }
    return hash;
}

static int difficultyRankOf(uint64_t gameInfo, unsigned difficultyAt, unsigned customAt) {
    unsigned difficulty = 0;
    if (!gameInfo || !readDword(gameInfo + difficultyAt, &difficulty)) return -1;
    if (difficulty < AGAIN_DIFFICULTIES) return (int)difficulty;
    if (difficulty != AGAIN_DIFFICULTY_CUSTOM) return -1;
    int lowest = AGAIN_DIFFICULTIES - 1;
    for (int k = 0; k < AGAIN_CHOICE_PARTS; ++k) {
        unsigned part = 0;
        if (!readDword(gameInfo + customAt + 4ull * (uint64_t)k, &part)
            || part >= AGAIN_DIFFICULTIES)
            return -1;
        if ((int)part < lowest) lowest = (int)part;
    }
    return lowest;
}

static int storyNow(void) {
    unsigned value = 0;
    return readDword(global_storyNowAt, &value) ? storyIndexOf((int)value)
                                                : AGAIN_NOT_HANDLED;
}

static int classicPlaythroughNow(void) {
    return global_playthroughClassic != 0;
}

static int newGamePlusSetOf(unsigned gameMode) {
    if (gameMode >= global_snapshotLayout->newGamePlusModes) return AGAIN_NOT_HANDLED;
    if (global_game != AGAIN_GAME_PART_TWO || gameMode != AGAIN_PART_TWO_NEW_GAME_PLUS)
        return (int)gameMode;
    return classicPlaythroughNow() ? AGAIN_NEW_GAME_PLUS_CLASSIC
                                   : AGAIN_NEW_GAME_PLUS_FULL_LOADOUT;
}

static void pointWords(const SnapshotKey* key, char* out, size_t room) {
    const SelectPoint* point = selectPointOf(key->story, key->task, key->startPoint);
    if (point)
        formatInto(out, room, "%s %d of %s", startPointKindWord[point->kind], point->number,
                   storyNameOf(key->story));
    else
        formatInto(out, room, "a start point of %s", storyNameOf(key->story));
}

static void setWords(const SnapshotKey* key, char* out, size_t room) {
    formatInto(out, room, "%s, %s", difficultyName[key->difficulty],
               newGamePlusModeName[key->newGamePlusMode]);
}

static int setIndexOf(const SnapshotKey* key) {
    return (key->story * AGAIN_NEW_GAME_PLUS_MOST + key->newGamePlusMode) * AGAIN_DIFFICULTIES
         + key->difficulty;
}

static int firstLineOfSet(const SnapshotKey* key) {
    return !InterlockedExchange(&global_snapshotSetLined[setIndexOf(key)], 1);
}

static int snapshotFileNameOf(const SnapshotKey* key, char* out, size_t room) {
    return formatInto(out, room, "%s_%s_%s_%s.bin", snapshotFilePrefix,
                      key->story ? global_snapshotLayout->secondStoryWord : mainStoryWord,
                      newGamePlusModeWord[key->newGamePlusMode],
                      difficultyWord[key->difficulty]);
}

static int snapshotFilePathOf(const SnapshotKey* key, const wchar_t* ending, wchar_t* out,
                              size_t room) {
    char name[MAX_PATH];
    return global_modFolderPath[0] && snapshotFileNameOf(key, name, sizeof(name))
        && _snwprintf_s(out, room, _TRUNCATE, L"%s\\%hs%s", global_modFolderPath, name,
                        ending) > 0;
}

static DWORD lastErrorOr(DWORD otherwise) {
    const DWORD error = GetLastError();
    return error ? error : otherwise;
}

static int readWhole(HANDLE file, void* to, DWORD bytes) {
    DWORD got = 0;
    return ReadFile(file, to, bytes, &got, nullptr) && got == bytes;
}

static int writeWhole(HANDLE file, const void* from, DWORD bytes) {
    DWORD put = 0;
    return WriteFile(file, from, bytes, &put, nullptr) && put == bytes;
}

static int skipBytes(HANDLE file, DWORD bytes) {
    LARGE_INTEGER step;
    step.QuadPart = (LONGLONG)bytes;
    return SetFilePointerEx(file, step, nullptr, FILE_CURRENT) != 0;
}

static uint32_t snapshotBuildStamp(void) {
    const uint32_t stamp = loaderGameTimeDateStamp();
    return global_game == AGAIN_GAME_PART_TWO && stamp == AGAIN_PART_TWO_SECOND_STAMP
         ? AGAIN_PART_TWO_STAMP : stamp;
}

static void fillFileHeader(SnapshotFileHeader* header, const SnapshotKey* key, uint32_t count) {
    memset(header, 0, sizeof(*header));
    memcpy(header->mark, snapshotFileMark, sizeof(header->mark));
    header->format = AGAIN_SNAPSHOT_FORMAT;
    header->game = (uint32_t)global_game;
    header->stamp = snapshotBuildStamp();
    header->story = (uint32_t)key->story;
    header->newGamePlusMode = (uint32_t)key->newGamePlusMode;
    header->difficulty = (uint32_t)key->difficulty;
    header->partCount = AGAIN_SNAPSHOT_PARTS;
    for (int part = 0; part < AGAIN_SNAPSHOT_PARTS; ++part)
        header->partBytes[part] = global_snapshotLayout->partBytes[part];
    header->entryCount = count;
}

static int fileHeaderFits(const SnapshotFileHeader* held, const SnapshotKey* key) {
    SnapshotFileHeader expected;
    fillFileHeader(&expected, key, 0);
    if (memcmp(held->mark, expected.mark, sizeof(expected.mark)) != 0
        || held->format != expected.format || held->game != expected.game)
        return AGAIN_SET_UNREADABLE;
    if (held->stamp != expected.stamp) return AGAIN_SET_OTHER_BUILD;
    if (held->story != expected.story || held->newGamePlusMode != expected.newGamePlusMode
        || held->difficulty != expected.difficulty || held->partCount != expected.partCount
        || memcmp(held->partBytes, expected.partBytes, sizeof(expected.partBytes)) != 0
        || held->entryCount > AGAIN_SNAPSHOT_ENTRIES_MOST)
        return AGAIN_SET_UNREADABLE;
    return AGAIN_SET_FITS;
}

static int packSnapshot(const unsigned char* raw, SIZE_T* packed) {
    COMPRESSOR_HANDLE compressor = nullptr;
    if (!CreateCompressor(COMPRESS_ALGORITHM_MSZIP, nullptr, &compressor)) return 0;
    const BOOL done = Compress(compressor, raw, global_snapshotRawBytes, global_packedBuffer,
                               AGAIN_SNAPSHOT_PACKED_MOST, packed);
    const DWORD error = done ? ERROR_SUCCESS : lastErrorOr(ERROR_INVALID_DATA);
    CloseCompressor(compressor);
    SetLastError(error);
    return done && *packed > 0 && *packed <= AGAIN_SNAPSHOT_PACKED_MOST;
}

static int unpackSnapshot(const unsigned char* packed, uint32_t bytes, SIZE_T* got) {
    DECOMPRESSOR_HANDLE decompressor = nullptr;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_MSZIP, nullptr, &decompressor)) return 0;
    const BOOL done = Decompress(decompressor, packed, bytes, global_preparedBuffer,
                                 global_snapshotRawBytes, got);
    CloseDecompressor(decompressor);
    return done != 0;
}

static int readCopyTask(int copy, uint64_t* task, uint64_t* startPoint) {
    const SnapshotLayout* layout = global_snapshotLayout;
    uint64_t gameplay = 0;
    if (!readQword(global_checkpointObject + snapshotPartAt[AGAIN_SNAPSHOT_GAMEPLAY], &gameplay)
        || !gameplay)
        return 0;
    const uint64_t at = gameplay
                      + (uint64_t)copy * layout->partBytes[AGAIN_SNAPSHOT_GAMEPLAY]
                      + layout->taskAt;
    if (!readQword(at, task) || !readQword(at + 8, startPoint)) return 0;
    *startPoint = plainStartPoint(*startPoint);
    return 1;
}

static int copyCheckpoint(int copy, unsigned char* raw) {
    size_t offset = 0;
    for (int part = 0; part < AGAIN_SNAPSHOT_PARTS; ++part) {
        const unsigned bytes = global_snapshotLayout->partBytes[part];
        uint64_t base = 0;
        if (!readQword(global_checkpointObject + snapshotPartAt[part], &base) || !base
            || !readMemory(base + (uint64_t)copy * bytes, raw + offset, bytes))
            return 0;
        offset += bytes;
    }
    return 1;
}

static void takeSnapshot(int copy, uint64_t task, uint64_t startPoint) {
    const SnapshotLayout* layout = global_snapshotLayout;
    unsigned selection = 0;
    if (!readDword(global_selectionModeAt, &selection) || selection != AGAIN_SELECTION_NONE)
        return;
    const int story = storyNow();
    if (story < 0 || !selectPointOf(story, task, startPoint)) return;
    SnapshotKey key = {};
    key.story = story;
    key.task = task;
    key.startPoint = startPoint;
    const uint64_t gameInfo = gameInfoNow();
    unsigned mode = 0;
    key.difficulty = difficultyRankOf(gameInfo, layout->difficultyAt, layout->customAt);
    if (key.difficulty < 0 || !readDword(gameInfo + layout->newGamePlusAt, &mode)
        || mode >= layout->newGamePlusModes) {
        if (!InterlockedExchange(&global_snapshotKeyUnread, 1))
            SetEvent(global_snapshotWaiting);
        return;
    }
    key.newGamePlusMode = newGamePlusSetOf(mode);
    LONG at = 0;
    for (;;) {
        at = global_snapshotsIn;
        if (at - global_snapshotsOut >= AGAIN_SNAPSHOT_SLOTS) {
            if (!InterlockedCompareExchange(&global_snapshotLostHeld, 1, 0)) {
                global_snapshotLostKey = key;
                MemoryBarrier();
                InterlockedExchange(&global_snapshotLostReady, 1);
                SetEvent(global_snapshotWaiting);
            }
            return;
        }
        if (InterlockedCompareExchange(&global_snapshotsIn, at + 1, at) == at) break;
    }
    SnapshotSlot* slot = &global_snapshotSlot[(unsigned)at % AGAIN_SNAPSHOT_SLOTS];
    slot->key = key;
    slot->usable = copyCheckpoint(copy, slot->raw);
    MemoryBarrier();
    InterlockedExchange(&slot->ready, 1);
    SetEvent(global_snapshotWaiting);
}

static void checkpointCommitted(void* registers, void*) {
    if (!global_snapshotTaking) return;
    const int copy = (int)(int32_t)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RBP);
    uint64_t task = 0, startPoint = 0;
    if (global_game == AGAIN_GAME_PART_ONE) {
        if (copy == AGAIN_ENCOUNTER_START_COPY
            && stackWordAt(registers, AGAIN_PART_ONE_COMMIT_RETURN_AT) == global_commitReturn[0]
            && readCopyTask(copy, &task, &startPoint))
            takeSnapshot(copy, task, startPoint);
        return;
    }
    if (copy < 0 || copy >= AGAIN_COPIES) return;
    const uint64_t back = stackWordAt(registers, AGAIN_PART_TWO_COMMIT_RETURN_AT);
    int allowed = 0;
    for (int k = 0; k < global_commitReturns; ++k)
        if (back == global_commitReturn[k]) allowed = 1;
    AcquireSRWLockExclusive(&global_snapshotLock);
    global_lastCommit.slot = copy;
    global_lastCommit.allowed = allowed;
    global_lastCommit.fresh = 1;
    ReleaseSRWLockExclusive(&global_snapshotLock);
    if (copy == 0 && allowed && readCopyTask(0, &task, &startPoint))
        takeSnapshot(0, task, startPoint);
}

static void checkpointCopied(void* registers, void*) {
    if (!global_snapshotTaking) return;
    const int destination =
        (int)(int32_t)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RDI);
    const int source = (int)(int32_t)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RSI);
    if (destination != 0) return;
    int take = 0;
    AcquireSRWLockExclusive(&global_snapshotLock);
    if (global_lastCommit.fresh && global_lastCommit.slot == source) {
        global_lastCommit.fresh = 0;
        take = global_lastCommit.allowed;
    }
    ReleaseSRWLockExclusive(&global_snapshotLock);
    uint64_t task = 0, startPoint = 0;
    if (take && readCopyTask(0, &task, &startPoint)) takeSnapshot(0, task, startPoint);
}

static DWORD copyKeptEntries(HANDLE old, HANDLE out, const SnapshotKey* key, uint32_t* count,
                             const char* point, const char* name) {
    SnapshotFileHeader held = {};
    const int fits = readWhole(old, &held, sizeof(held)) ? fileHeaderFits(&held, key)
                                                         : AGAIN_SET_UNREADABLE;
    if (fits == AGAIN_SET_OTHER_BUILD) {
        if (firstLineOfSet(key)) {
            char built[48];
            writeStampDate(built, sizeof(built), held.stamp);
            writeLog("the checkpoints kept in %s were made by another build of the game "
                     "(built on %s), so the checkpoint at %s replaces them", name, built,
                     point);
        }
        return ERROR_SUCCESS;
    }
    if (fits != AGAIN_SET_FITS) {
        if (firstLineOfSet(key))
            writeLog("the checkpoints kept in %s could not be read (the file does not begin "
                     "as the mod writes it), so the checkpoint at %s replaces them", name,
                     point);
        return ERROR_SUCCESS;
    }
    for (uint32_t i = 0; i < held.entryCount; ++i) {
        SnapshotEntryHeader one = {};
        const char* damage = nullptr;
        if (!readWhole(old, &one, sizeof(one)))
            damage = "the file ends early";
        else if (one.rawBytes != global_snapshotRawBytes || !one.packedBytes
                 || one.packedBytes > AGAIN_SNAPSHOT_PACKED_MOST)
            damage = "an entry's sizes are not as the mod writes them";
        else if (one.task == key->task && one.startPoint == key->startPoint) {
            if (skipBytes(old, one.packedBytes)) continue;
            damage = "the file could not be read on";
        } else if (!readWhole(old, global_carryBuffer, one.packedBytes))
            damage = "the file ends early";
        if (damage) {
            if (firstLineOfSet(key))
                writeLog("the checkpoints kept in %s could not all be read (%s), so those "
                         "after the damage are dropped as the checkpoint at %s is kept", name,
                         damage, point);
            return ERROR_SUCCESS;
        }
        if (!writeWhole(out, &one, sizeof(one))
            || !writeWhole(out, global_carryBuffer, one.packedBytes))
            return lastErrorOr(ERROR_WRITE_FAULT);
        ++*count;
    }
    return ERROR_SUCCESS;
}

static void keepSnapshot(const SnapshotSlot* slot) {
    const SnapshotKey* key = &slot->key;
    char point[128], set[96], name[MAX_PATH];
    pointWords(key, point, sizeof(point));
    setWords(key, set, sizeof(set));
    if (!slot->usable) {
        if (!InterlockedExchange(&global_snapshotCopyLined, 1))
            writeLog("the checkpoint at %s (%s) was not kept, since copying it from the "
                     "game's checkpoint faulted", point, set);
        return;
    }
    SnapshotEntryHeader entry = {};
    entry.task = key->task;
    entry.startPoint = key->startPoint;
    entry.checksum = checksumOf(slot->raw, global_snapshotRawBytes);
    GetSystemTimeAsFileTime(&entry.written);
    entry.rawBytes = global_snapshotRawBytes;
    SIZE_T packed = 0;
    if (!packSnapshot(slot->raw, &packed)) {
        writeLog("the checkpoint at %s (%s) was not kept, since it could not be packed "
                 "(Windows error %lu); the one kept before stays", point, set,
                 GetLastError());
        return;
    }
    entry.packedBytes = (uint32_t)packed;
    wchar_t path[MAX_PATH], fresh[MAX_PATH];
    if (!snapshotFileNameOf(key, name, sizeof(name))
        || !snapshotFilePathOf(key, L"", path, MAX_PATH)
        || !snapshotFilePathOf(key, L".new", fresh, MAX_PATH)) {
        writeLog("the checkpoint at %s (%s) was not kept, since the mod's folder has too "
                 "long a path for its file", point, set);
        return;
    }
    const HANDLE out = CreateFileW(fresh, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        writeLog("the checkpoint at %s (%s) could not be written to %s.new (Windows error "
                 "%lu); the one kept before stays", point, set, name, GetLastError());
        return;
    }
    SnapshotFileHeader header;
    fillFileHeader(&header, key, 0);
    uint32_t count = 0;
    DWORD error = writeWhole(out, &header, sizeof(header)) ? ERROR_SUCCESS
                                                           : lastErrorOr(ERROR_WRITE_FAULT);
    if (error == ERROR_SUCCESS) {
        const HANDLE old = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                                       OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                                       nullptr);
        if (old != INVALID_HANDLE_VALUE) {
            error = copyKeptEntries(old, out, key, &count, point, name);
            CloseHandle(old);
        } else {
            const DWORD opened = GetLastError();
            if (opened != ERROR_FILE_NOT_FOUND && opened != ERROR_PATH_NOT_FOUND)
                error = opened;
        }
    }
    if (error == ERROR_SUCCESS) {
        LARGE_INTEGER start = {};
        header.entryCount = count + 1;
        if (!writeWhole(out, &entry, sizeof(entry))
            || !writeWhole(out, global_packedBuffer, entry.packedBytes)
            || !SetFilePointerEx(out, start, nullptr, FILE_BEGIN)
            || !writeWhole(out, &header, sizeof(header)) || !FlushFileBuffers(out))
            error = lastErrorOr(ERROR_WRITE_FAULT);
    }
    if (!CloseHandle(out) && error == ERROR_SUCCESS) error = lastErrorOr(ERROR_WRITE_FAULT);
    if (error == ERROR_SUCCESS) {
        AcquireSRWLockExclusive(&global_snapshotFileLock);
        if (!MoveFileExW(fresh, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            error = lastErrorOr(ERROR_WRITE_FAULT);
        ReleaseSRWLockExclusive(&global_snapshotFileLock);
        if (error == ERROR_SUCCESS) return;
    }
    DeleteFileW(fresh);
    writeLog("the checkpoint at %s (%s) could not be written to %s (Windows error %lu); the "
             "one kept before stays", point, set, name, error);
}

static void sayTakingProblems(void) {
    if (global_snapshotLostReady && !InterlockedExchange(&global_snapshotLostLined, 1)) {
        char point[128], set[96];
        pointWords(&global_snapshotLostKey, point, sizeof(point));
        setWords(&global_snapshotLostKey, set, sizeof(set));
        writeLog("the checkpoint at %s (%s) was not kept, since the mod was still storing %d "
                 "earlier ones", point, set, AGAIN_SNAPSHOT_SLOTS);
    }
    if (global_snapshotKeyUnread && !InterlockedExchange(&global_snapshotKeyLined, 1))
        writeLog("a checkpoint at a select start point was not kept, since the game's "
                 "difficulty or New Game Plus mode could not be read as expected");
}

static DWORD WINAPI keepSnapshots(LPVOID) {
    for (;;) {
        WaitForSingleObject(global_snapshotWaiting, INFINITE);
        while (global_snapshotsOut != global_snapshotsIn) {
            SnapshotSlot* slot =
                &global_snapshotSlot[(unsigned)global_snapshotsOut % AGAIN_SNAPSHOT_SLOTS];
            if (!slot->ready) break;
            keepSnapshot(slot);
            InterlockedExchange(&slot->ready, 0);
            InterlockedIncrement(&global_snapshotsOut);
        }
        sayTakingProblems();
    }
}

static void waitForSnapshots(void) {
    if (!global_snapshotTaking) return;
    const ULONGLONG from = GetTickCount64();
    while (global_snapshotsOut != global_snapshotsIn
           && GetTickCount64() - from < AGAIN_SNAPSHOT_WAIT_MOST)
        Sleep(AGAIN_SNAPSHOT_WAIT_STEP);
}

static int readStartKey(uint64_t request, SnapshotKey* key, const char** why) {
    const SnapshotLayout* layout = global_snapshotLayout;
    unsigned type = 0, storyValue = 0;
    uint64_t given = 1, task = 0;
    *why = nullptr;
    key->story = AGAIN_NOT_HANDLED;
    if (!readDword(request + AGAIN_REQUEST_TYPE, &type) || type != AGAIN_CREATE_CHAPTER_SELECT
        || !readQword(request + AGAIN_REQUEST_TASK, &given) || given)
        return 0;
    if (!readQword(request + AGAIN_REQUEST_RESTORE_TASK, &task) || !task) {
        *why = "the task it starts could not be read";
        return 0;
    }
    const int story = readDword(request + AGAIN_REQUEST_STORY, &storyValue)
                    ? storyIndexOf((int)storyValue) : AGAIN_NOT_HANDLED;
    if (story < 0) {
        *why = "the story it starts could not be read as expected";
        return 0;
    }
    key->story = story;
    key->task = task;
    key->startPoint = 0;
    if (global_game == AGAIN_GAME_PART_TWO) {
        AcquireSRWLockExclusive(&global_conversionLock);
        const Conversion* c = &global_conversion;
        if (c->taskGiven && c->creatingThread == GetCurrentThreadId() && c->task == task)
            key->startPoint = c->startPoint;
        ReleaseSRWLockExclusive(&global_conversionLock);
    }
    const uint64_t gameInfo = gameInfoNow();
    const unsigned mode = startNewGamePlusOf(request, gameInfo, layout->newGamePlusAt);
    if (!gameInfo || mode >= layout->newGamePlusModes) {
        *why = "the New Game Plus mode chosen could not be read as expected";
        return 0;
    }
    const int set = newGamePlusSetOf(mode);
    const int difficulty = difficultyRankOf(gameInfo, layout->chosenDifficultyAt,
                                            layout->chosenCustomAt);
    if (difficulty < 0) {
        *why = "the difficulty chosen could not be read as expected";
        return 0;
    }
    key->newGamePlusMode = set;
    key->difficulty = difficulty;
    return 1;
}

static int findSnapshot(const SnapshotKey* key, char* why, size_t room, uint32_t* stamp) {
    why[0] = 0;
    wchar_t path[MAX_PATH];
    if (!snapshotFilePathOf(key, L"", path, MAX_PATH)) {
        formatInto(why, room, "the mod's folder has too long a path for its file");
        return AGAIN_SET_UNREADABLE;
    }
    SnapshotEntryHeader found = {};
    int result = AGAIN_SET_MISSING;
    AcquireSRWLockShared(&global_snapshotFileLock);
    const HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
            formatInto(why, room, "its file could not be opened (Windows error %lu)", error);
            result = AGAIN_SET_UNREADABLE;
        }
    } else {
        SnapshotFileHeader held = {};
        const int fits = readWhole(file, &held, sizeof(held)) ? fileHeaderFits(&held, key)
                                                              : AGAIN_SET_UNREADABLE;
        if (fits != AGAIN_SET_FITS) {
            *stamp = held.stamp;
            result = fits;
            if (fits == AGAIN_SET_UNREADABLE)
                formatInto(why, room, "its file does not begin as the mod writes it");
        } else {
            for (uint32_t i = 0; i < held.entryCount && result == AGAIN_SET_MISSING; ++i) {
                SnapshotEntryHeader one = {};
                if (!readWhole(file, &one, sizeof(one))
                    || one.rawBytes != global_snapshotRawBytes || !one.packedBytes
                    || one.packedBytes > AGAIN_SNAPSHOT_PACKED_MOST) {
                    formatInto(why, room, "its file ends early or holds an entry not as the "
                               "mod writes it");
                    result = AGAIN_SET_UNREADABLE;
                } else if (one.task != key->task || one.startPoint != key->startPoint) {
                    if (!skipBytes(file, one.packedBytes)) {
                        formatInto(why, room, "its file could not be read on (Windows error "
                                   "%lu)", GetLastError());
                        result = AGAIN_SET_UNREADABLE;
                    }
                } else if (!readWhole(file, global_foundBuffer, one.packedBytes)) {
                    formatInto(why, room, "its file ends early");
                    result = AGAIN_SET_UNREADABLE;
                } else {
                    found = one;
                    result = AGAIN_SET_FOUND;
                }
            }
        }
        CloseHandle(file);
    }
    ReleaseSRWLockShared(&global_snapshotFileLock);
    if (result != AGAIN_SET_FOUND) return result;
    SIZE_T got = 0;
    if (!unpackSnapshot(global_foundBuffer, found.packedBytes, &got)
        || got != global_snapshotRawBytes) {
        formatInto(why, room, "it could not be unpacked");
        return AGAIN_SET_UNREADABLE;
    }
    if (checksumOf(global_preparedBuffer, global_snapshotRawBytes) != found.checksum) {
        formatInto(why, room, "its check value does not match");
        return AGAIN_SET_UNREADABLE;
    }
    uint64_t task = 0, startPoint = 0;
    memcpy(&task, global_preparedBuffer + global_snapshotLayout->taskAt, sizeof(task));
    memcpy(&startPoint, global_preparedBuffer + global_snapshotLayout->taskAt + sizeof(task),
           sizeof(startPoint));
    if (task != key->task || plainStartPoint(startPoint) != key->startPoint) {
        formatInto(why, room, "it holds another start point");
        return AGAIN_SET_UNREADABLE;
    }
    return AGAIN_SET_FOUND;
}

static void snapshotFinding(void* registers, void*) {
    AcquireSRWLockExclusive(&global_preparedLock);
    memset(&global_preparedSnapshot, 0, sizeof(global_preparedSnapshot));
    global_keptWrittenRequest = 0;
    global_keptWrittenThread = 0;
    ReleaseSRWLockExclusive(&global_preparedLock);
    if (!global_snapshotStarts) return;
    const uint64_t request = loaderHookRegister(registers, LOADER_REGISTER_RSI);
    SnapshotKey key = {};
    const char* unread = nullptr;
    char point[128];
    if (!readStartKey(request, &key, &unread)) {
        if (!unread) return;
        if (key.story < 0)
            formatInto(point, sizeof(point), "a chapter select start point");
        else
            pointWords(&key, point, sizeof(point));
        writeLog("the start at %s was made without looking for a kept checkpoint, since %s",
                 point, unread);
        return;
    }
    waitForSnapshots();
    pointWords(&key, point, sizeof(point));
    for (int difficulty = key.difficulty; difficulty < AGAIN_DIFFICULTIES; ++difficulty) {
        SnapshotKey one = key;
        one.difficulty = difficulty;
        char why[160];
        uint32_t stamp = 0;
        AcquireSRWLockExclusive(&global_preparedLock);
        const int found = findSnapshot(&one, why, sizeof(why), &stamp);
        if (found == AGAIN_SET_FOUND) {
            global_preparedSnapshot.ready = 1;
            global_preparedSnapshot.thread = GetCurrentThreadId();
            global_preparedSnapshot.request = request;
            global_preparedSnapshot.key = one;
        }
        ReleaseSRWLockExclusive(&global_preparedLock);
        if (found == AGAIN_SET_FOUND) return;
        if (found == AGAIN_SET_OTHER_BUILD) {
            if (!firstLineOfSet(&one)) continue;
            char name[MAX_PATH], built[48];
            snapshotFileNameOf(&one, name, sizeof(name));
            writeStampDate(built, sizeof(built), stamp);
            writeLog("the checkpoints kept in %s were made by another build of the game "
                     "(built on %s), so they are not used; play keeps new ones in their "
                     "place", name, built);
        } else if (found == AGAIN_SET_UNREADABLE) {
            char set[96];
            setWords(&one, set, sizeof(set));
            writeLog("the checkpoint kept for %s (%s) could not be used (%s), so %s", point,
                     set, why, difficulty + 1 < AGAIN_DIFFICULTIES
                                   ? "one kept at a higher difficulty is looked for"
                                   : "the start is made without one");
        }
    }
}

#define AGAIN_CARRY_WRITTEN       1
#define AGAIN_CARRY_FAULTED       0
#define AGAIN_CARRY_UNPLACED      (-1)
#define AGAIN_CARRY_TRIM_FAULTED  (-2)
#define AGAIN_CARRY_BOTH          (-1)

static int setCountOf(const unsigned char* set) {
    int32_t count = 0;
    memcpy(&count, set + AGAIN_SET_COUNT_AT, sizeof(count));
    return count < 0 ? 0 : count > AGAIN_SET_ENTRIES_MOST ? AGAIN_SET_ENTRIES_MOST : (int)count;
}

static uint64_t entryIdOf(const unsigned char* set, int entry) {
    uint64_t id = 0;
    memcpy(&id, set + (size_t)entry * AGAIN_SET_ENTRY_BYTES, sizeof(id));
    return id;
}

static int kindListed(const CarryKinds* kinds, uint64_t id) {
    for (int i = 0; i < kinds->count; ++i)
        if (kinds->id[i] == id) return 1;
    return 0;
}

static void addKind(CarryKinds* kinds, uint64_t id) {
    if (!kindListed(kinds, id) && kinds->count < AGAIN_CARRY_KINDS_MOST)
        kinds->id[kinds->count++] = id;
}

static int addCarriedKinds(const unsigned char* set, CarryKinds* kinds) {
    if (!global_carrySites.trim) {
        const int count = setCountOf(set);
        for (int e = 0; e < count; ++e) {
            const uint64_t id = entryIdOf(set, e);
            if (keptAtStart(id)) addKind(kinds, id);
        }
        return 1;
    }
    alignas(16) unsigned char trimmed[AGAIN_SET_BYTES];
    memcpy(trimmed, set, sizeof(trimmed));
    int done = 0;
    AGAIN_TRY {
        ((InventoryTrim)(uintptr_t)global_carrySites.trim)(trimmed, AGAIN_TRIM_CARRIED_ONLY);
        done = 1;
    }
    AGAIN_EXCEPT { done = 0; }
    if (!done) return 0;
    const int kept = setCountOf(trimmed);
    for (int e = 0; e < kept; ++e) addKind(kinds, entryIdOf(trimmed, e));
    return 1;
}

static int overlayCarried(unsigned char* target, const unsigned char* source, int* dropped) {
    CarryKinds kinds;
    kinds.count = 0;
    if (!addCarriedKinds(target, &kinds) || !addCarriedKinds(source, &kinds)) return 0;
    const size_t bytes = AGAIN_SET_ENTRY_BYTES;
    const int sourceCount = setCountOf(source);
    int count = setCountOf(target);
    int placed[AGAIN_SET_ENTRIES_MOST] = {};
    int hole[AGAIN_SET_ENTRIES_MOST] = {};
    for (int e = 0; e < count; ++e) {
        const uint64_t id = entryIdOf(target, e);
        if (!kindListed(&kinds, id)) continue;
        int from = -1;
        for (int s = 0; s < sourceCount && from < 0; ++s)
            if (!placed[s] && entryIdOf(source, s) == id) from = s;
        if (from < 0) {
            hole[e] = 1;
            continue;
        }
        memcpy(target + (size_t)e * bytes, source + (size_t)from * bytes, bytes);
        placed[from] = 1;
    }
    for (int s = 0; s < sourceCount; ++s) {
        if (placed[s] || !kindListed(&kinds, entryIdOf(source, s))) continue;
        int at = -1;
        for (int e = 0; e < count && at < 0; ++e)
            if (hole[e]) at = e;
        if (at >= 0) {
            hole[at] = 0;
        } else if (count < AGAIN_SET_ENTRIES_MOST) {
            at = count++;
        } else {
            ++*dropped;
            continue;
        }
        memcpy(target + (size_t)at * bytes, source + (size_t)s * bytes, bytes);
        placed[s] = 1;
    }
    int kept = 0;
    for (int e = 0; e < count; ++e) {
        if (hole[e]) continue;
        if (kept != e) memcpy(target + (size_t)kept * bytes, target + (size_t)e * bytes, bytes);
        ++kept;
    }
    if (kept < count) memset(target + (size_t)kept * bytes, 0, (size_t)(count - kept) * bytes);
    const int32_t written = kept;
    memcpy(target + AGAIN_SET_COUNT_AT, &written, sizeof(written));
    return 1;
}

static int newGamePlusResetsFound(void) {
    for (int k = 0; k < AGAIN_RECORD_SETS; ++k)
        if (!global_carrySites.itemChoiceReset[k] || !global_carrySites.meleeWeaponReset[k])
            return 0;
    return 1;
}

static int applyCarryTo(uint64_t record, const unsigned char* held, int fullLoadout,
                        int healthFull, int builtAnew, int* dropped) {
    const CarrySites* c = &global_carrySites;
    const RecordLayout* r = c->recordLayout;
    unsigned char* at = (unsigned char*)(uintptr_t)record;
    memcpy(at + r->weaponUpgradesAt, held + r->weaponUpgradesAt,
           (size_t)AGAIN_RECORD_BLOCKS * r->weaponUpgradeBytes);
    memcpy(at + r->skillsAt, held + r->skillsAt, (size_t)AGAIN_RECORD_BLOCKS * r->skillBytes);
    memcpy(at + r->pendingAt, held + r->pendingAt,
           (size_t)AGAIN_RECORD_BLOCKS * r->pendingBytes);
    for (int k = 0; k < AGAIN_RECORD_SETS; ++k) {
        if (k == AGAIN_FLASHBACK_SET) continue;
        const size_t set = r->setsAt + (size_t)k * r->setBytes;
        const int started = at[r->setHeldAt + k] != 0;
        const int kept = held[r->setHeldAt + k] != 0;
        if (fullLoadout && kept) {
            const size_t choices = r->itemChoicesAt + (size_t)k * r->itemChoiceBytes;
            const size_t melee = r->meleeWeaponsAt + (size_t)k * r->meleeWeaponBytes;
            memcpy(at + set, held + set, r->setBytes);
            memcpy(at + choices, held + choices, r->itemChoiceBytes);
            memcpy(at + melee, held + melee, r->meleeWeaponBytes);
            at[r->setHeldAt + k] = held[r->setHeldAt + k];
            ((RecordPartClear)(uintptr_t)c->itemChoiceReset[k])(record + choices);
            ((RecordPartClear)(uintptr_t)c->meleeWeaponReset[k])(record + melee);
            continue;
        }
        const int carriedInto = !started && builtAnew && !fullLoadout && k == AGAIN_PAIRED_SET;
        if (!started && !carriedInto) continue;
        const int pair = k ? 0 : AGAIN_PAIRED_SET;
        const int source = kept ? k : held[r->setHeldAt + pair] ? pair : -1;
        if (source < 0) continue;
        unsigned char target[AGAIN_SET_BYTES];
        memcpy(target, at + set, sizeof(target));
        if (!overlayCarried(target, held + r->setsAt + (size_t)source * r->setBytes, dropped))
            return 0;
        memcpy(at + set, target, sizeof(target));
        if (carriedInto) at[r->setHeldAt + k] = 1;
    }
    if (healthFull) {
        const uint32_t health = r->startingHealth;
        memcpy(at + r->healthAt, &health, sizeof(health));
    }
    return 1;
}

static uint64_t carryRecordAt(uint64_t gameplay, int copy, int character) {
    return gameplay + (uint64_t)copy * global_carrySites.copyBytes
         + (uint64_t)character * global_carrySites.recordBytes;
}

static int writeCarry(const CarryState* carry, int character, int* dropped) {
    const CarrySites* c = &global_carrySites;
    uint64_t gameplay = 0;
    if (!readQword(c->gameplayAt, &gameplay) || !gameplay) return AGAIN_CARRY_UNPLACED;
    const int first = character == AGAIN_CARRY_BOTH ? 0 : character;
    const int last = character == AGAIN_CARRY_BOTH ? AGAIN_CHARACTERS - 1 : character;
    int ignored = 0;
    volatile int stage = 0, trimmed = 1;
    AGAIN_TRY {
        for (int copy = 0; copy < AGAIN_SNAPSHOT_COPIES_WRITTEN; ++copy)
            for (int k = first; k <= last; ++k)
                memcpy(global_carryBackup[copy][k],
                       (const void*)(uintptr_t)carryRecordAt(gameplay, copy, k), c->recordBytes);
        stage = 1;
        for (int copy = 0; copy < AGAIN_SNAPSHOT_COPIES_WRITTEN && trimmed; ++copy)
            for (int k = first; k <= last && trimmed; ++k)
                trimmed = applyCarryTo(carryRecordAt(gameplay, copy, k), carry->held[k],
                                       carry->fullLoadout, carry->healthFull, carry->builtAnew,
                                       copy ? &ignored : dropped);
        if (trimmed) stage = 2;
    }
    AGAIN_EXCEPT { }
    if (stage == 2) return AGAIN_CARRY_WRITTEN;
    if (stage == 1) {
        AGAIN_TRY {
            for (int copy = 0; copy < AGAIN_SNAPSHOT_COPIES_WRITTEN; ++copy)
                for (int k = first; k <= last; ++k)
                    memcpy((void*)(uintptr_t)carryRecordAt(gameplay, copy, k),
                           global_carryBackup[copy][k], c->recordBytes);
        }
        AGAIN_EXCEPT { }
    }
    return trimmed ? AGAIN_CARRY_FAULTED : AGAIN_CARRY_TRIM_FAULTED;
}

static void carryPointWords(const SnapshotKey* key, char* out, size_t room) {
    if (key->story < 0) formatInto(out, room, "a chapter select start point");
    else pointWords(key, out, room);
}

static void carryLine(const SnapshotKey* key, const char* why) {
    char point[128];
    carryPointWords(key, point, sizeof(point));
    writeLog("the New Game Plus start at %s was made without the completed game's %s, since %s",
             point, global_carriedWords, why);
}

static const char* carryResultWords(int result) {
    if (result == AGAIN_CARRY_UNPLACED) return "the game's checkpoint was not in place";
    if (result == AGAIN_CARRY_TRIM_FAULTED)
        return "the game's trim of an inventory set faulted, so the game's own were put back";
    return "writing them into the game's checkpoint faulted, so the game's own were put back";
}

static void carryDroppedLine(const SnapshotKey* key, int dropped) {
    if (!dropped) return;
    char point[128];
    carryPointWords(key, point, sizeof(point));
    writeLog("%d of the completed game's items did not fit into the started inventory at the New "
             "Game Plus start at %s", dropped, point);
}

static void carryKeyOf(uint64_t request, SnapshotKey* key) {
    unsigned storyValue = 0;
    memset(key, 0, sizeof(*key));
    key->story = readDword(request + AGAIN_REQUEST_STORY, &storyValue)
               ? storyIndexOf((int)storyValue) : AGAIN_NOT_HANDLED;
    readQword(request + AGAIN_REQUEST_RESTORE_TASK, &key->task);
    if (global_game != AGAIN_GAME_PART_TWO) return;
    AcquireSRWLockExclusive(&global_conversionLock);
    const Conversion* c = &global_conversion;
    if (c->taskGiven && c->creatingThread == GetCurrentThreadId() && c->task == key->task)
        key->startPoint = c->startPoint;
    ReleaseSRWLockExclusive(&global_conversionLock);
}

static void carryDropped(void) {
    AcquireSRWLockExclusive(&global_carryLock);
    global_carryState.phase = AGAIN_CARRY_NONE;
    ReleaseSRWLockExclusive(&global_carryLock);
}

static void carryTakeDropped(void) {
    AcquireSRWLockExclusive(&global_carryLock);
    if (global_carryState.phase == AGAIN_CARRY_TAKEN) global_carryState.phase = AGAIN_CARRY_NONE;
    ReleaseSRWLockExclusive(&global_carryLock);
}

static int startsPlaythrough(unsigned type) {
    return type >= AGAIN_CREATE_NEW_GAME && type <= AGAIN_CREATE_CHAPTER_SELECT;
}

static int heldStoryReplaced(uint64_t request) {
    unsigned storyValue = 0;
    const int story = readDword(request + AGAIN_REQUEST_STORY, &storyValue)
                    ? storyIndexOf((int)storyValue) : AGAIN_NOT_HANDLED;
    return (int)InterlockedExchange(&global_heldStory, (LONG)story);
}

static void carryLoading(void) {
    unsigned value = 0;
    const int story = readDword(global_saveStoryNowAt, &value) ? storyIndexOf((int)value)
                                                               : AGAIN_NOT_HANDLED;
    InterlockedExchange(&global_heldStory, (LONG)story);
    carryDropped();
}

static void carryKeptNoted(uint64_t request) {
    AcquireSRWLockExclusive(&global_carryLock);
    CarryState* s = &global_carryState;
    if (s->phase == AGAIN_CARRY_TAKEN && s->thread == GetCurrentThreadId() && s->request == request)
        s->keptWritten = 1;
    ReleaseSRWLockExclusive(&global_carryLock);
}

static uint64_t completionRecordAt(uint64_t store, int entry, int character) {
    return store + 8ull * AGAIN_RECORDS_MOST
         + ((uint64_t)entry + (uint64_t)AGAIN_RECORDS_MOST * (uint64_t)character)
               * global_carrySites.recordBytes;
}

static int completionRecordPrepared(unsigned char* record, int fullLoadout) {
    const CarrySites* c = &global_carrySites;
    const RecordLayout* r = c->recordLayout;
    unsigned char* copy = global_completionCopy;
    memcpy(copy, record, c->recordBytes);
    int done = 0;
    AGAIN_TRY {
        for (int list = 0; list < AGAIN_RECORD_BLOCKS; ++list)
            ((RecordPartClear)(uintptr_t)c->silencerStrip)(
                (uint64_t)(uintptr_t)(copy + r->weaponUpgradesAt
                                      + (size_t)list * r->weaponUpgradeBytes));
        for (int set = 0; fullLoadout && set < AGAIN_RECORD_SETS; ++set) {
            if (set == AGAIN_FLASHBACK_SET || !copy[r->setHeldAt + set]) continue;
            unsigned char* at = copy + r->setsAt + (size_t)set * r->setBytes;
            if (c->silencerDrop)
                ((RecordPartClear)(uintptr_t)c->silencerDrop)((uint64_t)(uintptr_t)at);
            else
                ((InventoryTrim)(uintptr_t)c->trim)(at, AGAIN_TRIM_SILENCER_ONLY);
        }
        done = 1;
    }
    AGAIN_EXCEPT { done = 0; }
    if (done) memcpy(record, copy, c->recordBytes);
    return done;
}

static void carryTaking(void* registers) {
    const CarrySites* c = &global_carrySites;
    const uint64_t request = loaderHookRegister(registers, LOADER_REGISTER_RSI);
    unsigned type = 0;
    if (!readDword(request + AGAIN_REQUEST_TYPE, &type) || !startsPlaythrough(type)) {
        carryTakeDropped();
        return;
    }
    carryDropped();
    const int heldStory = heldStoryReplaced(request);
    uint64_t given = 1;
    if (type != AGAIN_CREATE_CHAPTER_SELECT || !readQword(request + AGAIN_REQUEST_TASK, &given)
        || given)
        return;
    const uint64_t gameInfo = c->gameInfoRegister == AGAIN_NO_REGISTER
                            ? 0 : loaderHookRegister(registers, c->gameInfoRegister);
    const unsigned mode = startNewGamePlusOf(request, gameInfo, c->newGamePlusAt);
    if (!mode) return;
    SnapshotKey key;
    carryKeyOf(request, &key);
    if (heldStory >= 0 && key.story >= 0 && heldStory != key.story) return;
    if (mode >= c->newGamePlusModes) {
        carryLine(&key, "the New Game Plus mode chosen could not be read as expected");
        return;
    }
    int fullLoadout = mode == AGAIN_NEW_GAME_PLUS_FULL_LOADOUT;
    if (global_game == AGAIN_GAME_PART_TWO) fullLoadout = !classicPlaythroughNow();
    if (fullLoadout && !newGamePlusResetsFound()) {
        fullLoadout = 0;
        if (!InterlockedExchange(&global_loadoutResetLined, 1))
            writeLog("New Game Plus select starts that carry the completed game's weapons and "
                     "items (Full Loadout) are made with only its %s, as Classic starts are, "
                     "since the game's own reset of the weapon choices and melee weapons at its "
                     "New Game Plus start was not found as expected", global_carriedWords);
    }
    const RecordLayout* r = c->recordLayout;
    const char* why = nullptr;
    uint64_t store = 0;
    int held = 0;
    AcquireSRWLockExclusive(&global_carryLock);
    CarryState* s = &global_carryState;
    const int entry = readQword(recordStoreAt(), &store) ? completionEntryOf(store) : -1;
    if (entry < 0) why = "the game held no record of the completed game";
    for (int k = 0; k < AGAIN_CHARACTERS && !why; ++k)
        if (!readMemory(completionRecordAt(store, entry, k), s->held[k], c->recordBytes))
            why = "the completed game's record could not be read";
    for (int k = 0; k < AGAIN_CHARACTERS && !why; ++k)
        if (!completionRecordPrepared(s->held[k], fullLoadout))
            why = "the game's removal of the silencer from the completed game's record faulted";
    for (int k = 0; k < AGAIN_CHARACTERS && !why; ++k)
        for (int set = 0; set < AGAIN_RECORD_SETS; ++set)
            if (s->held[k][r->setHeldAt + set]) held = 1;
    if (!why && !held) why = "the completed game's record held no inventory";
    if (!why) {
        s->phase = AGAIN_CARRY_TAKEN;
        s->thread = GetCurrentThreadId();
        s->request = request;
        s->task = key.task;
        s->fullLoadout = fullLoadout;
        s->keptWritten = 0;
        s->healthFull = 0;
        s->builtAnew = 0;
        s->key = key;
    }
    ReleaseSRWLockExclusive(&global_carryLock);
    if (why) carryLine(&key, why);
}

static int storeHoldsTask(uint64_t chapterId, int* holds) {
    uint64_t table = 0;
    unsigned count = 0;
    *holds = 0;
    if (!readQword(recordStoreAt(), &table) || !table
        || !readDword(table + global_newGamePlusLayout->recordCount, &count)
        || count > AGAIN_RECORDS_MOST)
        return 0;
    for (unsigned k = 0; k < count; ++k) {
        uint64_t id = 0;
        if (!readQword(table + 8u * k, &id)) return 0;
        if (id == chapterId) *holds = 1;
    }
    return 1;
}

static uint64_t startRecordIdOfNode(uint64_t node) {
    uint64_t id = 0;
    global_startRecordIdOf(node, &id);
    return id;
}

static uint64_t chapterTaskNodeOf(uint64_t ordered, uint64_t restoreTask, uint64_t chapterId) {
    const uint64_t first = restoreTask ? taskNodeOf(ordered, restoreTask) : 0;
    if (first && startRecordIdOfNode(first) == chapterId) return first;
    unsigned listed = 0;
    if (!ordered || !readDword(ordered, &listed)
        || listed > AGAIN_ORDER_NODES_MOST(global_orderedStride))
        return 0;
    for (unsigned i = 0; i < listed; ++i) {
        uint64_t node = 0;
        if (!readQword(ordered + AGAIN_ORDER_NODES + 8ull * i, &node)) return 0;
        if (node && startRecordIdOfNode(node) == chapterId) return node;
    }
    return 0;
}

static int keptCheckpointFor(uint64_t request) {
    const DWORD thread = GetCurrentThreadId();
    AcquireSRWLockShared(&global_preparedLock);
    const PreparedSnapshot* held = &global_preparedSnapshot;
    const int kept = (held->ready && held->thread == thread && held->request == request)
                  || (global_keptWrittenRequest == request && global_keptWrittenThread == thread);
    ReleaseSRWLockShared(&global_preparedLock);
    return kept;
}

static int emptySetOf(uint64_t record, int set) {
    const RecordLayout* r = &partTwoRecordLayout;
    int done = 0;
    AGAIN_TRY {
        global_unplayedSetClear(record + r->setsAt + (uint64_t)set * r->setBytes);
        global_unplayedChoiceClear(record + r->itemChoicesAt + (uint64_t)set * r->itemChoiceBytes);
        global_unplayedMeleeClear(record + r->meleeWeaponsAt
                                  + (uint64_t)set * r->meleeWeaponBytes);
        *(volatile unsigned char*)(uintptr_t)(record + r->setHeldAt + (uint64_t)set) = 0;
        done = 1;
    }
    AGAIN_EXCEPT { done = 0; }
    return done;
}

static void unplayedSetsEmptying(void* registers) {
    if (!global_unplayedSetsPlaced) return;
    const uint64_t request = loaderHookRegister(registers, LOADER_REGISTER_RSI);
    unsigned type = 0, storyValue = 0;
    uint64_t given = 1, chapterId = 0, restoreTask = 0, gameplay = 0;
    int holds = 0;
    if (!readDword(request + AGAIN_REQUEST_TYPE, &type) || type != AGAIN_CREATE_CHAPTER_SELECT
        || !readQword(request + AGAIN_REQUEST_TASK, &given) || given)
        return;
    const char* why = nullptr;
    if (!readQword(request + AGAIN_REQUEST_CHAPTER_TASK, &chapterId) || !chapterId
        || !readQword(request + AGAIN_REQUEST_RESTORE_TASK, &restoreTask)
        || !readDword(request + AGAIN_REQUEST_STORY, &storyValue))
        why = "its task could not be read";
    else if (!storeHoldsTask(chapterId, &holds))
        why = "the game's chapter records could not be read";
    else if (holds || keptCheckpointFor(request))
        return;
    int character = -1, set = -1;
    if (!why) {
        int story = (int)storyValue;
        uint64_t node = 0;
        AGAIN_TRY {
            node = chapterTaskNodeOf(global_orderedList(&story, 0), restoreTask, chapterId);
            if (node) {
                character = global_playerCharacter(node, 0);
                set = inventorySetOf(node);
            }
        }
        AGAIN_EXCEPT { node = 0; }
        if (!node) why = "its task was not found in the story's ordered list of tasks";
        else if (character < 0 || character >= AGAIN_CHARACTERS)
            why = "the character of its task could not be read";
        else if (set < 0 || set >= AGAIN_RECORD_SETS)
            why = "the inventory set of its task could not be read";
        else if (!readQword(global_carrySites.gameplayAt, &gameplay) || !gameplay)
            why = "the game's checkpoint was not in place";
    }
    for (int copy = 0; !why && copy < AGAIN_SNAPSHOT_COPIES_WRITTEN; ++copy)
        for (int k = 0; !why && k < AGAIN_CHARACTERS; ++k)
            for (int each = 0; !why && each < AGAIN_RECORD_SETS; ++each)
                if ((k != character || each != set)
                    && !emptySetOf(carryRecordAt(gameplay, copy, k), each))
                    why = "emptying an inventory set faulted";
    if (!why) {
        AcquireSRWLockExclusive(&global_carryLock);
        CarryState* carry = &global_carryState;
        if (carry->phase == AGAIN_CARRY_TAKEN && carry->thread == GetCurrentThreadId()
            && carry->request == request)
            carry->builtAnew = 1;
        ReleaseSRWLockExclusive(&global_carryLock);
        return;
    }
    writeLog("a start whose chapter record the game built anew kept the inventory sets the game "
             "built for both characters, so one may later be given the other's weapons and "
             "items, since %s", why);
}

static void carryWriting(void* registers) {
    const uint64_t request = loaderHookRegister(registers, LOADER_REGISTER_RSI);
    int acted = 0, dropped = 0, result = AGAIN_CARRY_WRITTEN;
    SnapshotKey key = {};
    AcquireSRWLockExclusive(&global_carryLock);
    CarryState* s = &global_carryState;
    if (s->phase == AGAIN_CARRY_TAKEN && s->thread == GetCurrentThreadId()
        && s->request == request) {
        acted = 1;
        key = s->key;
        readQword(request + AGAIN_REQUEST_RESTORE_TASK, &s->task);
        s->healthFull = !s->keptWritten;
        result = writeCarry(s, AGAIN_CARRY_BOTH, &dropped);
        s->phase = result == AGAIN_CARRY_WRITTEN ? AGAIN_CARRY_SPAWNING : AGAIN_CARRY_NONE;
    }
    ReleaseSRWLockExclusive(&global_carryLock);
    if (!acted) return;
    if (result != AGAIN_CARRY_WRITTEN) carryLine(&key, carryResultWords(result));
    carryDroppedLine(&key, dropped);
}

static void carrySpawning(void* registers) {
    const CarrySites* c = &global_carrySites;
    int acted = 0, dropped = 0, result = AGAIN_CARRY_WRITTEN;
    const char* why = nullptr;
    SnapshotKey key = {};
    AcquireSRWLockExclusive(&global_carryLock);
    CarryState* s = &global_carryState;
    if (s->phase == AGAIN_CARRY_SPAWNING) {
        acted = 1;
        s->phase = AGAIN_CARRY_NONE;
        key = s->key;
        const uint64_t object = loaderHookRegister(registers, c->objectRegister);
        const int character =
            (int)(int32_t)(uint32_t)loaderHookRegister(registers, c->characterRegister);
        uint64_t node = 0, task = 0, gameplay = 0;
        if (!readQword(object + c->nodeAt, &node) || !readQword(node + AGAIN_NODE_ID, &task)
            || task != s->task)
            why = "the player's first start after its save was for another task";
        else if (character < 0 || character >= AGAIN_CHARACTERS)
            why = "the player's character could not be read";
        else if (!readQword(c->gameplayAt, &gameplay) || !gameplay
                 || (c->recordRegister != AGAIN_NO_REGISTER
                     && loaderHookRegister(registers, c->recordRegister)
                            != carryRecordAt(gameplay, 0, character)))
            why = "the game was not filling the player's record as expected";
        else
            result = writeCarry(s, character, &dropped);
    }
    ReleaseSRWLockExclusive(&global_carryLock);
    if (!acted) return;
    if (!why && result != AGAIN_CARRY_WRITTEN) why = carryResultWords(result);
    if (why) {
        char point[128];
        carryPointWords(&key, point, sizeof(point));
        writeLog("the New Game Plus start at %s did not get the completed game's %s back after "
                 "the game built the player's inventory, since %s", point, global_carriedWords,
                 why);
    }
    carryDroppedLine(&key, dropped);
}

static void carryCreating(void* registers) {
    const uint64_t request = loaderHookRegister(registers, LOADER_REGISTER_RSI);
    unsigned type = 0;
    if (!readDword(request + AGAIN_REQUEST_TYPE, &type) || !startsPlaythrough(type)) {
        carryTakeDropped();
        return;
    }
    carryDropped();
    if (type != AGAIN_CREATE_CHAPTER_SELECT) heldStoryReplaced(request);
}

static void carryCreated(void* registers, void*) {
    if (!global_carryPlaced) return;
    AGAIN_TRY { carryCreating(registers); }
    AGAIN_EXCEPT { faultLine(&global_carryFaulted, "work at a New Game Plus select start"); }
}

static void carryTaken(void* registers, void*) {
    if (!global_carryPlaced) return;
    AGAIN_TRY { carryTaking(registers); }
    AGAIN_EXCEPT { faultLine(&global_carryFaulted, "work at a New Game Plus select start"); }
}

static void carryWritten(void* registers, void*) {
    if (!global_carryPlaced) return;
    AGAIN_TRY { unplayedSetsEmptying(registers); }
    AGAIN_EXCEPT {
        faultLine(&global_unplayedSetsFaulted,
                  "work at a start whose chapter record the game built anew");
    }
    AGAIN_TRY { carryWriting(registers); }
    AGAIN_EXCEPT { faultLine(&global_carryFaulted, "work at a New Game Plus select start"); }
}

static void carrySpawned(void* registers, void*) {
    if (!global_carryPlaced) return;
    AGAIN_TRY { carrySpawning(registers); }
    AGAIN_EXCEPT { faultLine(&global_carryFaulted, "work at a New Game Plus select start"); }
}

static void resumeTaskBefore(uint64_t taskStates, uint64_t task) {
    uint16_t count = 0;
    memcpy(&count, (const void*)(uintptr_t)(taskStates + AGAIN_PART_TWO_TASK_STATES_COUNT),
           sizeof(count));
    if (count > AGAIN_PART_TWO_TASK_STATES_MOST) return;
    for (unsigned entry = 1; entry < count; ++entry) {
        uint64_t id = 0;
        memcpy(&id, (const void*)(uintptr_t)(taskStates + (uint64_t)entry * AGAIN_TASK_STATE_BYTES),
               sizeof(id));
        if (id != task) continue;
        unsigned char* status = (unsigned char*)(uintptr_t)(taskStates
            + (uint64_t)(entry - 1) * AGAIN_TASK_STATE_BYTES + AGAIN_TASK_STATE_STATUS);
        if (*status == AGAIN_TASK_STATUS_COMPLETED) *status = AGAIN_TASK_STATUS_ACTIVE;
        return;
    }
}

static int writeStartSnapshot(const SnapshotKey* key) {
    const SnapshotLayout* layout = global_snapshotLayout;
    uint64_t base[AGAIN_SNAPSHOT_PARTS];
    for (int part = 0; part < AGAIN_SNAPSHOT_PARTS; ++part)
        if (!readQword(global_checkpointObject + snapshotPartAt[part], &base[part])
            || !base[part])
            return -1;
    const size_t raw = global_snapshotRawBytes;
    const size_t keptEnd = (size_t)layout->taskAt + AGAIN_SNAPSHOT_KEPT_BYTES;
    volatile int stage = 0;
    AGAIN_TRY {
        for (int copy = 0; copy < AGAIN_SNAPSHOT_COPIES_WRITTEN; ++copy) {
            size_t offset = 0;
            for (int part = 0; part < AGAIN_SNAPSHOT_PARTS; ++part) {
                const size_t bytes = layout->partBytes[part];
                memcpy(global_backupBuffer + (size_t)copy * raw + offset,
                       (const void*)(uintptr_t)(base[part] + (uint64_t)copy * bytes), bytes);
                offset += bytes;
            }
        }
        stage = 1;
        for (int copy = 0; copy < AGAIN_SNAPSHOT_COPIES_WRITTEN; ++copy) {
            size_t offset = 0;
            for (int part = 0; part < AGAIN_SNAPSHOT_PARTS; ++part) {
                const size_t bytes = layout->partBytes[part];
                unsigned char* to =
                    (unsigned char*)(uintptr_t)(base[part] + (uint64_t)copy * bytes);
                const unsigned char* from = global_preparedBuffer + offset;
                if (part == AGAIN_SNAPSHOT_GAMEPLAY) {
                    memcpy(to, from, layout->taskAt);
                    memcpy(to + keptEnd, from + keptEnd, bytes - keptEnd);
                } else {
                    memcpy(to, from, bytes);
                }
                offset += bytes;
            }
        }
        stage = 2;
        if (global_taskStateReset)
            for (int copy = 0; copy < AGAIN_SNAPSHOT_COPIES_WRITTEN; ++copy)
                global_taskStateReset(base[AGAIN_SNAPSHOT_TASK_STATES]
                                          + (uint64_t)copy
                                                * layout->partBytes[AGAIN_SNAPSHOT_TASK_STATES],
                                      key->task);
        if (global_taskStateReset && global_game == AGAIN_GAME_PART_TWO && key->startPoint)
            for (int copy = 0; copy < AGAIN_SNAPSHOT_COPIES_WRITTEN; ++copy)
                resumeTaskBefore(base[AGAIN_SNAPSHOT_TASK_STATES]
                                     + (uint64_t)copy
                                           * layout->partBytes[AGAIN_SNAPSHOT_TASK_STATES],
                                 key->task);
        stage = 3;
    }
    AGAIN_EXCEPT { }
    if (stage == 3) return 1;
    if (stage >= 1) {
        AGAIN_TRY {
            for (int copy = 0; copy < AGAIN_SNAPSHOT_COPIES_WRITTEN; ++copy) {
                size_t offset = 0;
                for (int part = 0; part < AGAIN_SNAPSHOT_PARTS; ++part) {
                    const size_t bytes = layout->partBytes[part];
                    memcpy((void*)(uintptr_t)(base[part] + (uint64_t)copy * bytes),
                           global_backupBuffer + (size_t)copy * raw + offset, bytes);
                    offset += bytes;
                }
            }
        }
        AGAIN_EXCEPT { }
    }
    return 0;
}

static void snapshotWriting(void* registers, void*) {
    if (!global_snapshotStarts) return;
    const uint64_t request = loaderHookRegister(registers, LOADER_REGISTER_RSI);
    int prepared = 0, written = 0;
    const char* why = nullptr;
    SnapshotKey key = {};
    AcquireSRWLockExclusive(&global_preparedLock);
    PreparedSnapshot* held = &global_preparedSnapshot;
    if (held->ready && held->thread == GetCurrentThreadId()) {
        unsigned type = 0;
        uint64_t task = 0, copyTask = 0, copyStartPoint = 0;
        prepared = 1;
        key = held->key;
        if (held->request != request || !readDword(request + AGAIN_REQUEST_TYPE, &type)
            || type != AGAIN_CREATE_CHAPTER_SELECT
            || !readQword(request + AGAIN_REQUEST_RESTORE_TASK, &task) || task != key.task)
            why = "the save the game created was not the one it was found for";
        else if (!readCopyTask(0, &copyTask, &copyStartPoint)
                 || copyStartPoint != key.startPoint)
            why = "the game's checkpoint does not restore at that start point";
        else {
            const int result = writeStartSnapshot(&key);
            if (result < 0)
                why = "the game's checkpoint was not in place";
            else if (!result)
                why = "writing it into the game's checkpoint faulted, so the game's own was "
                      "put back";
            else {
                written = 1;
                global_keptWrittenRequest = request;
                global_keptWrittenThread = GetCurrentThreadId();
            }
        }
        memset(held, 0, sizeof(*held));
    }
    ReleaseSRWLockExclusive(&global_preparedLock);
    if (written) {
        carryKeptNoted(request);
        AcquireSRWLockExclusive(&global_conversionLock);
        global_spawnTask = 0;
        global_spawnLoadout = 0;
        global_spawnNewGamePlus = AGAIN_NEW_GAME_PLUS_UNSET;
        ReleaseSRWLockExclusive(&global_conversionLock);
        return;
    }
    if (!prepared) return;
    char point[128], set[96];
    pointWords(&key, point, sizeof(point));
    setWords(&key, set, sizeof(set));
    writeLog("the start at %s was made without its kept checkpoint (%s), since %s", point, set,
             why);
}

static int newGamePlusStarted(unsigned value) {
    const SnapshotLayout* layout = global_game == AGAIN_GAME_PART_ONE ? &partOneSnapshotLayout
                                                                       : &partTwoSnapshotLayout;
    if (value >= layout->newGamePlusModes) return AGAIN_NOT_HANDLED;
    return value != 0;
}

static int clearStartedSet(uint64_t record, int set) {
    const RecordLayout* r = global_recordLayout;
    const uint64_t list = set == AGAIN_PAIRED_SET ? 0 : (uint64_t)set;
    unsigned char* at = (unsigned char*)(uintptr_t)record;
    int cleared = 0;
    AGAIN_TRY {
        *(volatile uint32_t*)(at + r->healthAt) = r->startingHealth;
        const uint64_t items = record + r->setsAt + (uint64_t)set * r->setBytes;
        if (global_inventorySetClear) global_inventorySetClear(items);
        else memset((void*)(uintptr_t)items, 0, r->setBytes);
        global_itemChoiceClear(record + r->itemChoicesAt + (uint64_t)set * r->itemChoiceBytes);
        global_meleeWeaponClear(record + r->meleeWeaponsAt + (uint64_t)set * r->meleeWeaponBytes);
        at[r->setHeldAt + (uint64_t)set] = 0;
        global_weaponUpgradeClear(record + r->weaponUpgradesAt + list * r->weaponUpgradeBytes);
        memset(at + r->skillsAt + list * r->skillBytes, 0, r->skillBytes);
        unsigned char* pending = at + r->pendingAt + list * r->pendingBytes;
        for (int k = 0; k < AGAIN_PENDING_PARTS; ++k)
            memset(pending + r->pendingPartAt[k], 0, r->pendingPartBytes[k]);
        cleared = 1;
    }
    AGAIN_EXCEPT { cleared = 0; }
    return cleared;
}

static void upgradeFixSpawning(void) {
    if (!global_upgradeFixPlaced) return;
    int late = 0, unbuilt = 0, unpaid = 0, buying = 0;
    unsigned held = 0, pageMode = AGAIN_MODE_NONE;
    AcquireSRWLockExclusive(&global_upgradeLock);
    if (global_modeKept.armed) {
        late = 1;
        held = global_modeKept.kept;
    }
    if (global_upgradeGate.written) {
        late = 1;
        held = global_upgradeGate.held;
    }
    if (global_upgradeGate.armed) {
        unbuilt = 1;
        buying = global_upgradeGate.buying;
        pageMode = global_upgradeGate.pageMode;
    } else if (global_upgradeGate.owed) {
        unpaid = 1;
        pageMode = global_upgradeGate.pageMode;
    }
    memset(&global_modeKept, 0, sizeof(global_modeKept));
    memset(&global_upgradeGate, 0, sizeof(global_upgradeGate));
    ReleaseSRWLockExclusive(&global_upgradeLock);
    if (unbuilt)
        writeLog("the %s chosen started with its chapter's weapon upgrades and skills%s, since "
                 "the game did not build the player's inventory where expected",
                 pageMode == AGAIN_MODE_ENCOUNTERS ? "encounter" : "cinematic",
                 buying ? ", not its loadout's" : "");
    if (unpaid)
        writeLog("the %s chosen started without the weapon upgrades and skills of its loadout, "
                 "since the game's inventory build ended before its test of Encounter Select",
                 pageMode == AGAIN_MODE_ENCOUNTERS ? "encounter" : "cinematic");
    if (!late) return;
    writeDword(global_selectionModeAt, held);
    if (!InterlockedExchange(&global_upgradeLateLined, 1))
        writeLog("the game's selection mode was put back only at the next spawn after the "
                 "inventory build of an encounter or cinematic chosen");
}

static void upgradeFixArming(void* registers, uint64_t node, unsigned mode, int buying,
                             unsigned newGamePlus) {
    if (!global_upgradeFixPlaced) return;
    const int started = newGamePlusStarted(newGamePlus);
    if (started < 0) {
        if (buying)
            writeLog("the %s chosen starts with its chapter's weapon upgrades and skills, not its "
                     "loadout's, since the New Game Plus mode of its start could not be read",
                     mode == AGAIN_MODE_ENCOUNTERS ? "encounter" : "cinematic");
        else
            writeLog("the cinematic chosen keeps its chapter's weapon upgrades and skills, which "
                     "cinematic select does not give, since the New Game Plus mode of its start "
                     "could not be read");
    }
    if (started) return;
    if (global_game == AGAIN_GAME_PART_TWO) {
        AcquireSRWLockExclusive(&global_upgradeLock);
        memset(&global_upgradeGate, 0, sizeof(global_upgradeGate));
        global_upgradeGate.armed = 1;
        global_upgradeGate.buying = buying;
        global_upgradeGate.pageMode = mode;
        global_upgradeGate.thread = GetCurrentThreadId();
        global_upgradeGate.continuePoint =
            loaderHookRegister(registers, global_populateContinueRegister);
        ReleaseSRWLockExclusive(&global_upgradeLock);
        return;
    }
    const char* why = nullptr;
    int character = -1, set = -1, cleared = 0;
    uint64_t gameplay = 0;
    unsigned kept = 0;
    AGAIN_TRY {
        character = global_playerCharacter(node, 0);
        set = inventorySetOf(node);
    }
    AGAIN_EXCEPT { character = -1; set = -1; }
    if (character < 0 || character > 1)
        why = "the player's character could not be read";
    else if (set < 0 || set >= AGAIN_RECORD_SETS)
        why = "the player's inventory set could not be read";
    else if (!readQword(global_gameplayPartAt, &gameplay) || !gameplay)
        why = "the game's checkpoint was not in place";
    else {
        const uint64_t record = gameplay
            + partOneSnapshotLayout.partBytes[AGAIN_SNAPSHOT_GAMEPLAY]
            + (uint64_t)character * partOneSnapshotLayout.recordBytes;
        if (!clearStartedSet(record, set))
            why = "clearing the started inventory set faulted";
        else {
            cleared = 1;
            if (!buying)
                return;
            if (!readDword(global_selectionModeAt, &kept))
                why = "the game's selection mode could not be read";
            else if (!writeDword(global_selectionModeAt, AGAIN_SELECTION_ENCOUNTERS))
                why = "the game's selection mode could not be written";
            else {
                AcquireSRWLockExclusive(&global_upgradeLock);
                global_modeKept.armed = 1;
                global_modeKept.thread = GetCurrentThreadId();
                global_modeKept.kept = kept;
                ReleaseSRWLockExclusive(&global_upgradeLock);
            }
        }
    }
    if (!why) return;
    if (buying && cleared)
        writeLog("the %s chosen starts without the weapon upgrades and skills of its loadout, "
                 "since %s", mode == AGAIN_MODE_ENCOUNTERS ? "encounter" : "cinematic", why);
    else if (buying)
        writeLog("the %s chosen starts with its chapter's weapon upgrades and skills, not its "
                 "loadout's, since %s", mode == AGAIN_MODE_ENCOUNTERS ? "encounter" : "cinematic",
                 why);
    else
        writeLog("the cinematic chosen keeps its chapter's weapon upgrades and skills, which "
                 "cinematic select does not give, since %s", why);
}

static void selectionModeRestoring(void*, void*) {
    if (!global_upgradeFixPlaced) return;
    int armed = 0;
    unsigned kept = 0;
    AcquireSRWLockExclusive(&global_upgradeLock);
    if (global_modeKept.armed && global_modeKept.thread == GetCurrentThreadId()) {
        armed = 1;
        kept = global_modeKept.kept;
        memset(&global_modeKept, 0, sizeof(global_modeKept));
    }
    ReleaseSRWLockExclusive(&global_upgradeLock);
    if (armed) writeDword(global_selectionModeAt, kept);
}

static void upgradeGateOwing(void* registers, uint64_t continuePoint) {
    if (!global_upgradeFixPlaced || global_game != AGAIN_GAME_PART_TWO) return;
    const DWORD thread = GetCurrentThreadId();
    int matched = 0, unpaid = 0, buying = 0;
    unsigned pageMode = AGAIN_MODE_NONE;
    AcquireSRWLockExclusive(&global_upgradeLock);
    UpgradeGate* gate = &global_upgradeGate;
    if (gate->armed && gate->thread == thread && gate->continuePoint == continuePoint) {
        gate->armed = 0;
        matched = 1;
        buying = gate->buying;
        pageMode = gate->pageMode;
    } else if (gate->thread == thread) {
        unpaid = gate->owed;
        if (unpaid) pageMode = gate->pageMode;
        gate->owed = 0;
    }
    ReleaseSRWLockExclusive(&global_upgradeLock);
    if (unpaid)
        writeLog("the %s chosen started without the weapon upgrades and skills of its loadout, "
                 "since the game's inventory build ended before its test of Encounter Select",
                 pageMode == AGAIN_MODE_ENCOUNTERS ? "encounter" : "cinematic");
    if (!matched) return;
    const uint64_t record = loaderHookRegister(registers, LOADER_REGISTER_R14);
    const uint64_t frame = loaderHookRegister(registers, LOADER_REGISTER_RBP);
    const int given = (int)(int32_t)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_R12);
    const int set = given == -1 ? 0 : given;
    unsigned character = 0;
    uint64_t gameplay = 0;
    const char* why = nullptr;
    if (!readDword(frame + AGAIN_PART_TWO_BUILDER_CHARACTER, &character) || character > 1
        || !readQword(global_gameplayPartAt, &gameplay) || !gameplay
        || record != gameplay + partTwoSnapshotLayout.partBytes[AGAIN_SNAPSHOT_GAMEPLAY]
                              + (uint64_t)character * partTwoSnapshotLayout.recordBytes)
        why = "the game's inventory build was not filling the player's record as expected";
    else if (set < 0 || set >= AGAIN_RECORD_SETS)
        why = "the game's inventory build was for an inventory set the mod does not know";
    else if (!clearStartedSet(record, set))
        why = "clearing the started inventory set faulted";
    if (why) {
        if (buying)
            writeLog("the %s chosen starts with its chapter's weapon upgrades and skills, not "
                     "its loadout's, since %s",
                     pageMode == AGAIN_MODE_ENCOUNTERS ? "encounter" : "cinematic", why);
        else
            writeLog("the cinematic chosen keeps its chapter's weapon upgrades and skills, which "
                     "cinematic select does not give, since %s", why);
        return;
    }
    if (!buying) return;
    AcquireSRWLockExclusive(&global_upgradeLock);
    if (gate->thread == thread && !gate->armed) {
        gate->owed = 1;
        gate->frame = frame;
    }
    ReleaseSRWLockExclusive(&global_upgradeLock);
}

static void upgradeGateTested(void* registers, void*) {
    if (!global_upgradeFixPlaced) return;
    const uint64_t frame = loaderHookRegister(registers, LOADER_REGISTER_RBP);
    int owed = 0;
    unsigned pageMode = AGAIN_MODE_NONE;
    AcquireSRWLockExclusive(&global_upgradeLock);
    UpgradeGate* gate = &global_upgradeGate;
    if (gate->owed && gate->thread == GetCurrentThreadId() && gate->frame == frame) {
        gate->owed = 0;
        owed = 1;
        pageMode = gate->pageMode;
    }
    ReleaseSRWLockExclusive(&global_upgradeLock);
    if (!owed) return;
    unsigned held = 0;
    const char* why = nullptr;
    if (!readDword(global_selectionModeAt, &held))
        why = "the game's selection mode could not be read";
    else if (!writeDword(global_selectionModeAt, AGAIN_SELECTION_ENCOUNTERS))
        why = "the game's selection mode could not be written";
    if (why) {
        writeLog("the %s chosen starts without the weapon upgrades and skills of its loadout, "
                 "since %s", pageMode == AGAIN_MODE_ENCOUNTERS ? "encounter" : "cinematic", why);
        return;
    }
    AcquireSRWLockExclusive(&global_upgradeLock);
    gate->held = held;
    gate->written = 1;
    ReleaseSRWLockExclusive(&global_upgradeLock);
}

static void upgradeGatePassed(void* registers, void*) {
    if (!global_upgradeFixPlaced) return;
    const uint64_t frame = loaderHookRegister(registers, LOADER_REGISTER_RBP);
    int written = 0;
    unsigned held = 0;
    AcquireSRWLockExclusive(&global_upgradeLock);
    UpgradeGate* gate = &global_upgradeGate;
    if (gate->written && gate->thread == GetCurrentThreadId() && gate->frame == frame) {
        gate->written = 0;
        held = gate->held;
        written = 1;
    }
    ReleaseSRWLockExclusive(&global_upgradeLock);
    if (written) writeDword(global_selectionModeAt, held);
}

static const uint64_t readerSearchBack = 0x8000;

static uint64_t functionStartBefore(uint64_t site) {
    if (!inCode(site) || site < global_textBase + 2) return 0;
    const uint64_t lowest = site - global_textBase > readerSearchBack + 2
                          ? site - readerSearchBack : global_textBase + 2;
    const uint64_t first = lowest - 2;
    uint8_t* bytes = (uint8_t*)malloc((size_t)(site - first));
    if (!bytes) return 0;
    uint64_t start = 0;
    if (site > first && readGameBytes(first, bytes, (size_t)(site - first)))
        for (uint64_t at = site; at >= lowest && !start; --at)
            if (bytes[at - 1 - first] == 0xCC && bytes[at - 2 - first] == 0xCC)
                start = at;
    free(bytes);
    return start;
}

static int codeDwordIs(uint64_t address, unsigned int expected) {
    unsigned int value = 0;
    return readGameBytes(address, &value, sizeof(value)) && value == expected;
}


static const unsigned gameInfoPreorderBonus = 0x48C0;
static const unsigned gameInfoDeluxeBonus = 0x48C4;
static const int difficultyGrounded = 5;
static const char* const gameInfoPattern =
    "33 D2 33 C9 E8 ?? ?? ?? ?? 48 63 A8 38 48 00 00 83 FD FF";
static const int gameInfoCallAt = 5;

static const char* const startChoicePattern =
    "83 BF ?? ?? ?? ?? FF 75 0C 8B 05 ?? ?? ?? ?? 89 87 ?? ?? ?? ?? 8B 83 ?? ?? "
    "?? ?? 85 C0 89 83";
static const int startModeFieldAt = 0x02;
static const int startChoiceReadAt = 0x0B;
static const int startModeStoreAt = 0x11;
static const int startSiteAt = 0x1B;

static const char* const chapterTestPattern =
    "83 BF ?? ?? ?? ?? 00 74 0E 83 BF ?? ?? ?? ?? 00 BE 02 00 00 00 7C 05 BE "
    "03 00 00 00";
static const int chapterTestModeAt = 0x02;
static const int chapterTestChapterAt = 0x0B;

static const char* const commitPattern =
    "83 BE ?? ?? 00 00 03 0F 84 ?? ?? ?? ?? 83 BB A8 47 00 00 00 0F 85";
static const int commitKindAt = 0x02;
static const int commitPathsAt = 0x09;
static const char* const speedRunPathPattern =
    "40 84 FF 74 ?? 48 8B CE E8 ?? ?? ?? ?? 84 C0 74 ?? 33 D2 8D 4A 09 E8 ?? "
    "?? ?? ?? BA 01 00 00 00 48 8B C8 4C 8B 08 44 8D 42 01 41 FF 51 08 44 8B "
    "86 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? 8B 96 ?? ?? ?? ?? E8";
static const int speedRunSkipAt = 0x04;
static const int speedRunChapterAt = 0x31;
static const int speedRunModeAt = 0x3E;
static const char* const otherPathsPattern =
    "83 BE ?? ?? ?? ?? 00 7C ?? 33 D2 8D 4A 09 E8 ?? ?? ?? ?? BA 02 00 00 00 "
    "48 8B C8 44 8B C2 4C 8B 08 41 FF 51 08 8B 96 ?? ?? ?? ?? 48 8D 0D ?? ?? "
    "?? ?? E8 ?? ?? ?? ?? EB ?? 48 8B CE E8 ?? ?? ?? ?? 84 C0 74 ?? 33 D2 8D "
    "4A 09 E8 ?? ?? ?? ?? BA 01 00 00 00 48 8B C8 4C 8B 08 44 8D 42 01 41 FF "
    "51 08 8B 96 ?? ?? ?? ?? 48 8D 0D";
static const int otherChapterTestAt = 0x02;
static const int otherChapterAt = 0x27;
static const int otherModeAt = 0x64;

static const char* const headerFirstPattern =
    "8B 46 0C 85 C0 75 0D 38 05 ?? ?? ?? ?? 75 05 45 33 C0 EB 03 41 B0 01 41 "
    "8B CE BA 20 00 00 00 83 F8 01 0F 44 CA";
static const int headerFirstTestAt = 0x1F;
static const char* const headerSecondPattern =
    "44 8B 46 0C 45 85 C0 75 0D 44 38 05 ?? ?? ?? ?? 75 04 33 C9 EB 02 B1 01 "
    "41 8B C6 41 83 F8 01 BA 20 00 00 00 0F 44 C2";
static const int headerSecondTestAt = 0x18;

static const char* const optionTextsPattern =
    "48 B8 15 DB CA 0F BA 43 C7 2B 48 89 45 80 48 B8 B2 55 4B 74 7B 34 FF 2B "
    "48 89 45 88 C7 44 24 60 02 00 00 00 E9";
static const int optionTextFirstAt = 0x02;
static const int optionTextSecondAt = 0x10;
static const int optionTextsJumpAt = 0x24;
static const uint64_t firstOptionTextBelowRbp = 0x80;
static const uint64_t partOneOptionTextBelowRbp = 0x79;

static const int rowHiddenSiteAt = 0x04;
static const char* const partTwoRowHiddenPattern =
    "48 8B 4B 08 48 BA FF A9 F2 FB 91 F1 3F 66 48 3B CA";
static const char* const partTwoRowHiddenSiteCode = "48 BA FF A9 F2 FB 91 F1 3F 66";
static const char* const partOneRowHiddenPattern =
    "48 8B 4B 08 48 8B E8 48 B8 DC A4 AF FF F6 AA 19 60 48 3B C8";
static const char* const partOneRowHiddenSiteCode = "48 8B E8 48 B8 DC A4 AF FF F6 AA 19 60";
static const char* const partOnePagePushPattern = "84 C0 74 05 BA 0A 00 00 00 48 8B CF E8";
static const int partOnePagePushCallAt = 0x0C;
static const char* const pagePushEntryCode = "48 89 4C 24 08";
static const char* const partOneRowTextsPattern =
    "48 89 45 97 49 8B 06 4C 8D 4D 07 4C 8D 45 17";
static const int partOneRowTextsSiteAt = 0x04;
static const char* const partOneRowTextsSiteCode = "49 8B 06 4C 8D 4D 07";
static const char* const partOneRowRangePattern =
    "48 B8 CB 8F 3B 30 FB 5D 60 38 48 3B C8 0F 85 ?? ?? ?? ?? 8B 05 ?? ?? ?? ?? FF C8 E9";
static const int partOneRowRangeValueAt = 0x15;
static const int partOneRowRangeSiteAt = 0x1B;
static const char* const jumpSiteCode = "E9";
static const char* const partOneComponentUpdatePattern =
    "40 53 48 83 EC 20 48 8B 01 48 8B D9 FF 90 50 03 00 00 48 85 C0 74 27 48 "
    "8B 10 48 8B C8 FF 92 90 00 00 00 84 C0 74 17";
static const char* const partOneBoxFlagPattern =
    "39 98 6C C7 03 00 8B 05 ?? ?? ?? ?? 0F 95 C1 F7 D8 45 1A C0 44 22 C1 8B 8E A0 40 00 00";
static const int partOneBoxFlagAreaAt = 0x08;
static const int partOneBoxFlagSiteAt = 0x17;
static const char* const partOneBoxFlagSiteCode = "8B 8E A0 40 00 00";

static const char* const rangePattern = "8B 05 ?? ?? ?? ?? FF C8 89 06 E9";
static const int rangeChoiceReadAt = 0x02;
static const int rangeJumpAt = 0x0A;

static const char* const positionPattern = "8B 05 ?? ?? ?? ?? FF C8 E9";
static const int positionChoiceReadAt = 0x02;
static const int positionJumpAt = 0x08;

static const char* const movePattern = "8D 46 01 89 05 ?? ?? ?? ?? E9";
static const int moveChoiceStoreAt = 0x05;
static const int moveJumpAt = 0x09;

static const char* const accessPushPattern =
    "C7 85 88 00 00 00 01 00 00 00 4C 8D 85 80 00 00 00 48 8D 15 ?? ?? ?? ?? "
    "48 8B CB E8 ?? ?? ?? ?? E9 ?? ?? ?? ?? 83 FA 04 0F 85";
static const int accessPushSiteAt = 0x0A;
static const int accessPageNameAt = 0x14;
static const char* const flowOpening =
    "48 89 5C 24 10 48 89 74 24 18 55 57 41 54 41 56 41 57 48 8D AC 24 C0 FE "
    "FF FF 48 81 EC 40 02 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 38 01 "
    "00 00 4C 8B F9";

static const char* const moderatePattern =
    "44 0F B6 C6 BA 03 00 00 00 49 8B CE E8 ?? ?? ?? ?? 89 35 ?? ?? ?? ?? E9";
static const int moderateStepCallAt = 0x0D;
static const int moderateChoiceStoreAt = 0x13;
static const int moderateSiteAt = 0x17;

static const char* const componentUpdatePattern =
    "40 53 48 83 EC 20 48 8B 01 48 8B D9 FF 90 20 03 00 00 48 85 C0 74 27 48 "
    "8B 10 48 8B C8 FF 92 98 00 00 00 84 C0 74 17";
static const int componentSourceAt = 0x17;
static const unsigned sourceIdAt = 0x08;
static const unsigned sourceChangedAt = 0x31;

static const char* const confirmBoxPattern =
    "41 39 9F ?? ?? ?? ?? 0F 95 C0 44 0F B6 F0 39 1D ?? ?? ?? ?? 44 0F 44 F7 "
    "48 63 86 C8 40 00 00";
static const int confirmBoxModeAt = 0x03;
static const int confirmBoxAreaAt = 0x10;
static const int confirmBoxSiteAt = 0x18;
static const char* const groundedTitlePattern =
    "41 83 BF ?? ?? ?? ?? 00 0F 95 C3 33 D2 33 C9 E8 ?? ?? ?? ?? 44 0F B6 C3 "
    "8B 90 C8 40 00 00 48 8D 4C 24 60 E8 ?? ?? ?? ?? 48 8B 10 48 8B CF E8 ?? "
    "?? ?? ?? 33 D2 33 C9";
static const int groundedTitleModeAt = 0x03;
static const int groundedTitleSiteAt = 0x14;
static const char* const groundedBodyPattern =
    "83 B8 C8 40 00 00 05 75 22 48 BB ?? ?? ?? ?? ?? ?? ?? ?? 48 B8 ?? ?? ?? "
    "?? ?? ?? ?? ?? 41 83 BF ?? ?? ?? ?? 00 48 0F 44 D8 EB 0A";
static const int groundedBodySiteAt = 0x1D;
static const int groundedBodyModeAt = 0x20;
static const char* const descriptionPattern =
    "83 FA 02 75 ?? E8 ?? ?? ?? ?? 49 B9 84 A3 5E 0C 9C 96 92 E2 49 B8 B5 94 "
    "6F 70 33 AE 23 10 C7 44 24 28 02 00 00 00";
static const int descriptionSiteAt = 0x1E;

static const int storeReadAt = 0x37;
static const int storeCountAt = 0x0A;
static const char* const storeReadCode =
    "48 8B 15 ?? ?? ?? ?? 44 8B 82 ?? ?? ?? ?? 45 85 C0 74";
static const unsigned storeRecordWordsBytes = 0x180;
static const char* const recordsCopyPattern =
    "48 8B 0D ?? ?? ?? ?? 48 03 CF 48 8B 13 C5 F8 77 E8 ?? ?? ?? ?? 48 81 C7 "
    "?? ?? ?? ?? 48 8D 5B 08 48 83 EE 01 75 DA 48 8B 7C 24 40 48 85 FF 74 1F "
    "48 8B 0D ?? ?? ?? ?? 48 81 C1 00 41 00 00 49 03 CE 41 B8 70 1F 00 00 48 "
    "8B D7 E8 ?? ?? ?? ?? 33 FF 48 8B 5C 24 38 41 FF C7 49 81 C6 ?? ?? ?? ??";
static const int recordsCopyCheckpointsAt = 0x03;
static const int recordsCopyRecordAt = 0x18;
static const int recordsCopyCheckpointAt = 0x5C;

static const char* const collectiblesEmptyPattern =
    "48 8B 05 ?? ?? ?? ?? C5 F9 EF C0 C4 C1 7C 11 84 06 ?? ?? ?? ?? C4 C1 78 "
    "11 84 06 ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? C4 C1 7C 11 84 06 ?? ?? ?? ?? "
    "C4 C1 78 11 84 06 ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? 89 BC 28 ?? ?? ?? ?? "
    "48 8B 05 ?? ?? ?? ?? 89 BC 28 ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? 89 BC 28 "
    "?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? 89 BC 28 ?? ?? ?? ?? 41 83 FF ?? 74";
static const int collectibleBitsSets = 2;
static const int emptyBitsAt[collectibleBitsSets] = { 0x11, 0x2C };
static const int emptyBitsRestAt[collectibleBitsSets] = { 0x1B, 0x36 };
static const int collectibleLists = 4;
static const int emptyListCountAt[collectibleLists] = { 0x44, 0x52, 0x60, 0x6E };
static const int emptyCheckpointsAt[] = { 0x03, 0x22, 0x3D, 0x4B, 0x59, 0x67 };
static const int emptyRecordsTestAt = 0x75;
static const unsigned collectibleBitsBytes = 0x30;
static const unsigned collectibleBitsWideBytes = 0x20;

static const char* const loadedPattern =
    "45 0F BE CC 45 8B C5 48 8D 57 18 48 8D 0D ?? ?? ?? ?? C5 F8 77 E8";
static const int loadedSiteAt = 4;
static const char* const loadedSiteCode = "45 8B C5 48 8D 57 18";
static const char* const workerSlotReadPattern =
    "48 8B 4F 08 E8 ?? ?? ?? ?? 44 8B E8 84 DB 0F 84 ?? ?? ?? ?? 48 8B 4F 10 "
    "48 89 8C 24 ?? ?? ?? ?? 48 8D 94 24 ?? ?? ?? ?? 48 8D 8C 24 ?? ?? ?? ?? "
    "E8 ?? ?? ?? ?? 41 BE 01 00 00 00 83 7F 04 02";
static const int workerSlotCallAt = 0x05;
static const int workerSlotSkipAt = 0x10;
static const int loadedSkippedTo = 0x2A;
static const char* const workerSlotCode =
    "83 79 0C 02 B8 FF FF FF FF 75 03 8B 41 14 C3";
static const unsigned saverWorkerAt = 0x08;
static const unsigned saverKindAt = 0x04;
static const unsigned saverKindGame = 2;

static const char* const resetLoopPattern =
    "40 38 2D ?? ?? ?? ?? 74 0C 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 41 C7 86 "
    "C8 E6 FF FF E8 03 00 00 66 41 89 AE CC E6 FF FF";
static const int resetHoldsLeaAt = 0x56;
static const int resetSetLeaAt = 0x69;
static const int resetMeleeLeaAt = 0x9A;
static const int resetDoneAt = 0xF8;

static const int mainSet = 0;

static const char* const setBuildPattern =
    "40 55 53 56 57 41 54 41 55 41 56 41 57 48 81 EC 38 07 00 00 48 8D 6C 24 "
    "20 48 8B 05 ?? ?? ?? ?? 48 33 C5 48 89 85 08 07 00 00 49 8B D8 48 89 5D "
    "08 89 55 04 4C 8B F1 33 D2 49 8B C9 E8";

static const char* const setChosenPattern =
    "0F B6 87 A0 00 00 00 C0 E8 04 24 01 88 45 A8 4C 69 E3 80 20 00 00 4C 03 "
    "25 ?? ?? ?? ?? 48 BA 6A 0A 4B 32 42 FE 6E CC 44 8B C3 48 8D 0D ?? ?? ?? "
    "?? E8 ?? ?? ?? ?? 41 8B 87 40 57 00 00";
static const int setChosenSiteAt = 0x36;

static const char* const loadAnimationsSignature =
    "void __cdecl Gui2::WidgetFile::LoadAnimations(class jdom::Static::ValuePtr)";
static const char* const parseDataSignature =
    "class jdom::Static::ValuePtr __cdecl jdom::ParseData(const char *,unsigned "
    "__int64,class HeapAllocator *)";
static const char* const scriptLookupSignature =
    "const struct ScriptValue *__cdecl ScriptManager::Lookup(class StringId64)";

static const char* const playerPattern =
    "48 8B 0D ?? ?? ?? ?? 33 C0 48 85 C9 74 ?? 8B 15 ?? ?? ?? ?? 85 D2 74 ?? "
    "48 8B 49 ?? 48 85 C9 74 ?? 39 91 ?? 00 00 00 75 ?? 90 48 8B C1 C6 41 ?? "
    "01";
static const int playerHandleAt = 3;
static const int playerIdAt = 16;
static const int playerObjectAt = 27;
static const int playerProcessIdAt = 35;

static const char* const givePattern =
    "57 48 81 EC 80 00 00 00 8B FA 48 8B D9 E8 ?? ?? ?? ?? 48 85 C0 74 4D 48 "
    "8B 88 C8 2E 00 00 48 8D 54 24 40 45 33 C0 44 8B CF";
static const int giveControllerAt = 26;

static const unsigned inventorySlot = 0x1D0;
static const char* const inventoryCode = "48 8D 41 10 C3";
static const unsigned inventoryAt = 0x10;
static const unsigned inventoryEntry = 0x38;
static const unsigned entryHeldAt = 0x10;
static const unsigned inventoryEntriesMost = 128;
static const unsigned upgradeGainSlot = 0x1B8;
static const unsigned upgradeLossSlot = 0x1C0;
static const char* const upgradeGainPattern =
    "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 55 41 54 41 55 41 56 41 57 "
    "48 8D 6C 24 C9 48 81 EC E0 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 "
    "45 27 48 8B 01 48 8B DA 48 8B F1 FF 90 D0 01 00 00 48 8B 16 48 8B CE 4C "
    "8B F0 FF 92 20 02 00 00";
static const char* const upgradeLossPattern =
    "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 48 83 EC 20 48 8B 01 48 "
    "8B DA 48 8B F1 FF 90 D0 01 00 00 48 8B CB 48 8B E8 E8 ?? ?? ?? ?? 48 8B "
    "F8 48 85 C0 74 ?? 48 8B 50 78";
static const int gainRecordCallAt = 0x50;
static const char* const gainRecordCall =
    "4C 8B 7E 08 48 8B CB 4C 8B E0 E8 ?? ?? ?? ?? 45 33 ED 48 8B F8 48 85 C0 "
    "0F 84 ?? ?? ?? ?? 48 8B 50 78";
static const int gainRecordTargetAt = 0x0B;
static const char* const recordLookupCode =
    "40 57 48 83 EC 30 48 B8 74 A5 A8 BD 44 0B F1 43 48 8B D1 48 8B C8 E8 ?? "
    "?? ?? ?? 48 8B F8 48 85 C0 0F 84 ?? ?? ?? ?? 48 B8 ?? ?? ?? ?? ?? ?? ?? "
    "?? 48 39 47 F8";
static const int recordTypeAt = 0x29;
static const int lossBonusAt = 0x3A;
static const char* const lossBonusCode =
    "48 85 D2 74 0D 48 85 ED 74 08 48 8B CD E8 ?? ?? ?? ?? 48 8B 87 90 00 00 "
    "00 48 85 C0 74 46 44 8B 8E 08 04 00 00 45 33 DB 41 8B D3 45 85 C9 74 34 "
    "4C 8B 96 10 04 00 00 8B CA 48 03 C9 44 8B C2 49 39 04 CA";
static const int lossAmountAt = 0x8B;
static const char* const lossAmountCode = "43 8B 44 C2 08 2B 47 18";
static const unsigned bonusCountAt = 0x408;
static const unsigned bonusEntriesAt = 0x410;
static const unsigned bonusBytes = 0x10;
static const unsigned bonusAmountAt = 0x08;
static const unsigned bonusEntriesMost = 256;
static const unsigned recordRecipeAt = 0x78;
static const unsigned recordBonusItemAt = 0x90;
static const unsigned recordBonusAt = 0x18;
static const unsigned mapValuesAt = 0x10;

static const char* const upgradeTestPattern =
    "33 C0 4C 8D 0D ?? ?? ?? ?? 84 D2 49 BA 74 A5 A8 BD 44 0B F1 43 4C 8B C1 "
    "49 8B D2 4C 0F 45 C8 48 8D 0D ?? ?? ?? ?? E9";
static const int upgradeDisabledAt = 5;
static const int upgradeMapIdAt = 13;
static const int upgradeBitsAt = 34;
static const int upgradeWords = 4;
static const int upgradesMost = 256;

static const char* const scriptContextPattern =
    "48 83 EC 38 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 28 B9 05 00 00 00 "
    "E8 ?? ?? ?? ?? 84 C0 74 2F 48 8D 54 24 20 48 C7 44 24 20 00 00 00 00 B9 "
    "05 00 00 00 E8 ?? ?? ?? ?? 48 8B 44 24 20 48 8B 4C 24 28 48 33 CC E8 ?? "
    "?? ?? ?? 48 83 C4 38 C3 48 8D 05";
static const char* const contextInstancePattern =
    "48 63 C3 48 6B C8 38 48 8B 04 31 48 8B 5C 24 40 48 8B 74 24 48 48 83 C4 "
    "30 5F C3";
static const char* const contextInstanceOpening =
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 30 8B DA 48 8B F1 85 D2 0F 89 "
    "?? ?? ?? ?? 8B 99 80 03 00 00 83 FB FF 0F 8D";
static const unsigned contextDepthAt = 0x380;
static const unsigned contextEntryBytes = 0x38;
static const unsigned contextEntriesMost = 16;
static const char* const instanceOfCode =
    "48 85 C9 74 10 F6 41 08 04 75 0A 48 8B 01 48 FF A0 D8 00 00 00 33 C0 C3";
static const char* const instanceScriptPattern =
    "C6 47 32 01 90 48 8B CF E8 ?? ?? ?? ?? 48 85 C0 74 ?? 48 39 58 ?? 75";
static const int instanceCallAt = 0x09;
static const int instanceScriptByteAt = 0x15;

static const char* const saveListPattern =
    "48 B9 06 6E 72 EE DC D3 BE C5 0F B6 54 24 7E F6 C2 10 75 16 F6 C2 01 48 "
    "B8 E8 61 09 FA 1E F9 3E BB";
static const int saveListTextAt = 0x21;
static const char* const saveListTextCode = "48 0F 44 C1 48 8B C8 EB 75";
static const int saveListJumpAt = 0x08;
static const char* const textAnsweredPattern =
    "48 8D 4C 24 38 E8 ?? ?? ?? ?? 48 8B C3 EB 07 48 8D 05 ?? ?? ?? ??";
static const int textAnsweredAt = 0x16;
static const char* const textAnsweredCode = "48 8B 4C 24 50";
static const char* const cardHeaderPattern =
    "48 8D 4C 24 ?? E8 ?? ?? ?? ?? 4C 89 74 24 38 4D 8D 85 D0 01 00 00 48 8D "
    "54 24 ?? 48 8D 4C 24 38 E8";
static const int cardHeaderAt = 0x04;
static const int cardHeaderAgainAt = 0x1A;
static const char* const cardTimePattern =
    "0F B6 44 24 ?? A8 02 75 04 A8 10 74 03 49 8B FF 48 89 7B 30 41 83 FC 03 "
    "7E 0E 48 8B 45 18 48 89 43 38 4C 89 7B 40 EB 0E 4C 89 73 38 4C 89 7B 40 "
    "41 83 FC 01 7E 04 4C 8B 75 08 4C 89 73 48 4C 89 7B 50 48 B9 99 C6 F3 90 "
    "3C E2 28 70";
static const int cardFlagsAt = 0x04;
static const int cardTimeSiteAt = 0x3A;

enum ClassicPatternIndex {
    classicGameInfo, classicPlayer, classicGive, classicStartChoice, classicChapterTest,
    classicCommit, classicSpeedRun, classicOtherPaths, classicHeaderFirst,
    classicHeaderSecond, classicLoaded, classicWorkerSlotRead, classicResetLoop,
    classicSetBuild, classicOptionTexts, classicRange, classicPosition, classicMove,
    classicModerate, classicAccessPush, classicComponentUpdate, classicConfirmBox,
    classicGroundedTitle, classicGroundedBody, classicDescription, classicRecordsCopy,
    classicCollectiblesEmpty, classicUpgradeTest, classicUpgradeGain, classicUpgradeLoss,
    classicSetChosen, classicPlainCall, classicScriptContext, classicContextInstance,
    classicInstanceOf, classicInstanceScript, classicSaveList, classicTextAnswered,
    classicCardTime, classicCardHeader, classicRowHidden,
    classicPatternCount
};

static const char* const classicPatternText[classicPatternCount] = {
    gameInfoPattern, playerPattern, givePattern, startChoicePattern, chapterTestPattern,
    commitPattern, speedRunPathPattern, otherPathsPattern, headerFirstPattern,
    headerSecondPattern, loadedPattern, workerSlotReadPattern, resetLoopPattern,
    setBuildPattern, optionTextsPattern, rangePattern, positionPattern, movePattern,
    moderatePattern, accessPushPattern, componentUpdatePattern, confirmBoxPattern,
    groundedTitlePattern, groundedBodyPattern, descriptionPattern, recordsCopyPattern,
    collectiblesEmptyPattern, upgradeTestPattern, upgradeGainPattern, upgradeLossPattern,
    setChosenPattern, plainCallCode, scriptContextPattern, contextInstancePattern,
    instanceOfCode, instanceScriptPattern, saveListPattern, textAnsweredPattern,
    cardTimePattern, cardHeaderPattern, partTwoRowHiddenPattern,
};

struct ClassicSites {
    uint64_t start;
    uint64_t rowChoice;
    uint64_t commit;
    uint64_t fullLoadoutText;
    uint64_t stepFunction;
    uint64_t optionTexts;
    uint64_t rangeJump;
    uint64_t positionJump;
    uint64_t moveJump;
    uint64_t accessPush;
    uint64_t moderateSite;
    uint64_t componentSource;
    uint64_t timeLine;
    unsigned cardHeader;
    uint64_t headerFirst;
    uint64_t headerSecond;
    uint64_t loaded;
    uint64_t resetDone;
    int64_t  recordFromR14;
    uint64_t setBuild;
    uint64_t reader;
    uint64_t parseData;
    uint64_t scriptLookup;
    uint64_t playerHandle;
    uint64_t playerId;
    unsigned playerObject;
    unsigned playerProcessId;
    unsigned controllerAt;
    uint64_t upgradeBits;
    uint64_t upgradeDisabled;
    uint64_t upgradeMapId;
    uint64_t upgradeGain;
    uint64_t upgradeLoss;
    uint64_t upgradeRecordType;
    uint64_t scriptContext;
    unsigned instanceScriptAt;
};

static ClassicSites global_classicSites = {};

static int global_classicOffered = 0;
static int global_locksFound = 0;
static int global_scriptsFound = 0;
static int global_askerFound = 0;


static int gameInfoNumber(unsigned at, int fallback) {
    const uint64_t info = gameInfoNow();
    unsigned int value = 0;
    return info && readDword(info + at, &value) ? (int)value : fallback;
}

static int classicNow(void) {
    return global_playthroughClassic
        && gameInfoNumber(partTwoSnapshotLayout.newGamePlusAt, -1)
               == (int)AGAIN_PART_TWO_NEW_GAME_PLUS;
}


static const char* const newGamePageName = "menu/page-new-game-access";
static const char* const startButtonName = "buttonConfirmAccessSettings";
static const char* const modeSettingName = "new-game-new-game-plus-mode";
static const char* const rowGuid = "4e47502b4d6f6465436c617373696331";

static const unsigned char documentNull = 0;
static const unsigned char documentNumber = 1;
static const unsigned char documentFloat = 2;
static const unsigned char documentTrueFalse = 3;
static const unsigned char documentText = 4;
static const unsigned char documentArray = 5;
static const unsigned char documentObject = 6;
static const unsigned documentCountAt = 0x04;
static const unsigned documentValuesAt = 0x08;
static const unsigned documentKindsAt = 0x10;
static const unsigned documentKeysAt = 0x18;
static const int documentDepthMost = 64;
static const unsigned documentEntriesMost = 262144;
static const size_t pageTextRoom = 1024u * 1024u;
static const int pageRebuildsMost = 8;
static const int hexKeysMost = 256;
static const size_t documentTextMost = 2048;

static const char* const pageKeyName[] = {
    "alignH", "alignV", "anchorMaxN.x", "anchorMaxN.y", "anchorMinN.x",
    "anchorMinN.y", "animation", "animationsPath", "autoScroll", "autoSize",
    "autoSizeMode", "blurScreen", "capStyle", "cipherId", "class", "closed",
    "color.a", "currentFrame", "curveTypes", "dataSource", "defaultEngineClass",
    "defaultFocus", "defaultScript", "depth", "effect", "engineClass",
    "extraVisibleVertical", "faceId", "fcolor.a", "flowDirection",
    "flowGridSize.x", "flowGridSize.y", "flowMargins.b", "flowMargins.l",
    "flowMargins.r", "flowMargins.t", "flowSpacing", "focusDirection",
    "focusWrap", "focusable", "fps", "grid", "guid", "inheritAlpha",
    "inheritRotation", "inheritScale", "inheritTint", "isHoverable",
    "isMaskInverted", "isMaskOrClip", "items", "joinStyle", "keyframes",
    "keys", "label", "labels", "lang", "layoutMode", "legendContents",
    "lineWidth", "locked", "loop", "multiline", "name", "noSpawn",
    "onMouseClick", "parent", "pivotAs.x", "pivotAs.y", "pivotN.x",
    "pivotN.y", "pointSize", "pointsUv", "range", "rate",
    "rectSizeDelta.height", "rectSizeDelta.width", "resizeDirection",
    "rotation", "saveProfileOnPop", "scale.x", "scale.y", "size", "source",
    "style", "tags", "text", "textTracking.x", "textTracking.y", "tint.blend",
    "tint.end", "tint.start", "toolTipSourceContainer", "tracking.x",
    "tracking.y", "ttsId", "type", "values", "visible",
};
static const int pageKeyCount =
    (int)(sizeof(pageKeyName) / sizeof(pageKeyName[0]));
static uint64_t global_pageKeyId[sizeof(pageKeyName) / sizeof(pageKeyName[0])];

static const char rowFormat[] =
    "{\"anchorMaxN.x\": 1.0, \"anchorMaxN.y\": 0.0, \"anchorMinN.x\": 0.0, "
    "\"anchorMinN.y\": 0.0, \"animation\": {\"keyframes\": {}}, "
    "\"cipherId\": \"MENU_NGP_MODE\", \"class\": \"Reference\", "
    "\"color.a\": 255, \"depth\": %s, \"focusable\": 1, \"guid\": \"%s\", "
    "\"inheritAlpha\": 1, \"inheritRotation\": 1, \"inheritScale\": 1, "
    "\"inheritTint\": 0, \"isHoverable\": 1, \"isMaskInverted\": 0, "
    "\"isMaskOrClip\": 0, \"layoutMode\": \"Unspecified\", \"locked\": 0, "
    "\"name\": \"selectorNewGamePlusMode\", \"noSpawn\": 0, "
    "\"parent\": \"%s\", \"pivotAs.x\": 0.0, \"pivotAs.y\": %s, "
    "\"pivotN.x\": 0.0, \"pivotN.y\": 0.0, \"rectSizeDelta.height\": 58.0, "
    "\"rectSizeDelta.width\": 0.0, \"rotation\": 0.0, \"scale.x\": 1.0, "
    "\"scale.y\": 1.0, "
    "\"source\": \"%s\", "
    "\"tags\": {\"dataSource\": \"%s\"}, \"tint.blend\": 0.0, "
    "\"tint.end\": 4294967295, \"tint.start\": 4294967295, \"visible\": 1}";

struct HexKey {
    uint64_t id;
    uint64_t written;
};

static const char* const rowSourceName = "menu/components/selector-default.widget";

struct PageLayout {
    uint64_t items;
    int      startIndex;
    int      rowPresent;
    uint64_t rowItem;
    int      rowSourceKept;
    char     startParent[64];
    double   startDepth;
    double   startY;
};

struct PageText {
    char*  text;
    size_t used;
    size_t room;
    int    failed;
};

typedef void (*ParseDataFn)(void* slot, const char* text, uint64_t length,
                            void* allocator);

static HexKey        global_hexKeys[hexKeysMost];
static int           global_hexKeyCount = 0;
static uint64_t      global_parseSlot[16];
static volatile LONG global_rowAdded = 0;
static volatile LONG global_rowOffered = 0;
static volatile LONG global_pageBusy = 0;
static int           global_pageRebuilds = 0;
static int           global_pageSaid = 0;
static uint64_t      global_sourceKeyId = 0;

static const int saidPageNotRead = 1;
static const int saidPageNoStart = 2;
static const int saidPageTooLarge = 4;
static const int saidPageParse = 8;
static const int saidPageScope = 16;
static const int saidPageRebuilds = 32;

static const char* const noClassic =
    "the start page has no New Game+ Mode row and every New Game Plus is Full "
    "Loadout";

static void pageFailed(int which, const char* what) {
    if (global_pageSaid & which) return;
    global_pageSaid |= which;
    writeLog("%s, so %s", what,
             global_game == AGAIN_GAME_PART_ONE
             ? "the start page's New Game+ Mode row keeps its two positions and chapter, "
               "encounter and cinematic select starts show no New Game+ Mode row"
             : noClassic);
}

static uint64_t engineMemoryScope(void) {
    const uint64_t block = __readgsqword(0x20);
    uint64_t first = 0, scope = 0;
    if (!block || !readQword(block, &first) || !first) return 0;
    if (!readQword(first + 0x38, &scope)) return 0;
    return scope;
}

static int readCollection(uint64_t collection, unsigned* count,
                          uint64_t* values, uint64_t* kinds, uint64_t* keys) {
    *count = 0;
    *values = *kinds = *keys = 0;
    return readDword(collection + documentCountAt, count)
        && *count <= documentEntriesMost
        && readQword(collection + documentValuesAt, values)
        && readQword(collection + documentKindsAt, kinds)
        && readQword(collection + documentKeysAt, keys);
}

static int objectMember(uint64_t object, uint64_t id, uint64_t* value,
                        unsigned char* kind) {
    unsigned count = 0;
    uint64_t values = 0, kinds = 0, keys = 0;
    if (!readCollection(object, &count, &values, &kinds, &keys) || !keys)
        return 0;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t key = 0;
        if (!readQword(keys + 8ull * i, &key) || key != id) continue;
        return readQword(values + 8ull * i, value)
            && readByte(kinds + i, kind);
    }
    return 0;
}

static int memberText(uint64_t object, const char* key, char* out,
                      size_t room) {
    uint64_t value = 0;
    unsigned char kind = 0;
    out[0] = 0;
    return objectMember(object, idOfName(key), &value, &kind)
        && kind == documentText && readText(value, out, room);
}

static int memberNumber(uint64_t object, const char* key, double* out) {
    uint64_t value = 0;
    unsigned char kind = 0;
    if (!objectMember(object, idOfName(key), &value, &kind)) return 0;
    if (kind == documentNumber) {
        *out = (double)(int64_t)value;
        return 1;
    }
    if (kind != documentFloat) return 0;
    float number = 0.0f;
    const uint32_t bits = (uint32_t)value;
    memcpy(&number, &bits, sizeof(number));
    *out = (double)number;
    return 1;
}

static uint64_t widgetFileObject(uint64_t document) {
    unsigned char kind = 0, elementKind = 0;
    unsigned count = 0;
    uint64_t values = 0, kinds = 0, keys = 0, file = 0;
    if (!readByte(document, &kind) || kind != documentArray
        || !readCollection(document, &count, &values, &kinds, &keys)
        || count < 1 || !readQword(values, &file)
        || !readByte(kinds, &elementKind) || elementKind != documentObject)
        return 0;
    return file;
}

static int examinePage(uint64_t file, PageLayout* layout) {
    memset(layout, 0, sizeof(*layout));
    layout->startIndex = -1;
    unsigned char kind = 0;
    if (!objectMember(file, idOfName("items"), &layout->items, &kind)
        || kind != documentArray)
        return 0;
    unsigned count = 0;
    uint64_t values = 0, kinds = 0, keys = 0;
    if (!readCollection(layout->items, &count, &values, &kinds, &keys))
        return 0;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t item = 0;
        unsigned char itemKind = 0;
        if (!readQword(values + 8ull * i, &item) || !readByte(kinds + i, &itemKind)
            || itemKind != documentObject)
            continue;
        char text[128];
        uint64_t tags = 0;
        unsigned char tagsKind = 0;
        if (!layout->rowPresent && objectMember(item, idOfName("tags"), &tags, &tagsKind)
            && tagsKind == documentObject
            && memberText(tags, "dataSource", text, sizeof(text))
            && strcmp(text, modeSettingName) == 0) {
            layout->rowPresent = 1;
            layout->rowItem = item;
            layout->rowSourceKept = memberText(item, "source", text, sizeof(text))
                                 && strcmp(text, rowSourceName) == 0;
        }
        if (layout->startIndex < 0
            && memberText(item, "name", text, sizeof(text))
            && strcmp(text, startButtonName) == 0) {
            layout->startIndex = (int)i;
            memberText(item, "parent", layout->startParent,
                       sizeof(layout->startParent));
            memberNumber(item, "depth", &layout->startDepth);
            memberNumber(item, "pivotAs.y", &layout->startY);
        }
    }
    return 1;
}

static void putBytes(PageText* page, const char* bytes, size_t length) {
    if (page->failed) return;
    if (length >= page->room - page->used) {
        page->failed = 1;
        return;
    }
    memcpy(page->text + page->used, bytes, length);
    page->used += length;
    page->text[page->used] = 0;
}

static void putWords(PageText* page, const char* words) {
    putBytes(page, words, strlen(words));
}

static void putQuoted(PageText* page, const char* text) {
    putBytes(page, "\"", 1);
    for (const unsigned char* at = (const unsigned char*)text; *at; ++at) {
        char escaped[8];
        if (*at == '"' || *at == '\\') {
            escaped[0] = '\\';
            escaped[1] = (char)*at;
            putBytes(page, escaped, 2);
        } else if (*at < 0x20) {
            formatInto(escaped, sizeof(escaped), "\\u%04x", (unsigned)*at);
            putWords(page, escaped);
        } else {
            putBytes(page, (const char*)at, 1);
        }
    }
    putBytes(page, "\"", 1);
}

static void floatText(double number, char* out, size_t room) {
    if (number != number || number > 3.0e38 || number < -3.0e38) {
        formatInto(out, room, "0.0");
        return;
    }
    char plain[48];
    formatInto(plain, sizeof(plain), "%.9g", number);
    if (strchr(plain, '.')) {
        formatInto(out, room, "%s", plain);
        return;
    }
    const char* exponent = strpbrk(plain, "eE");
    if (exponent)
        formatInto(out, room, "%.*s.0%s", (int)(exponent - plain), plain,
                   exponent);
    else
        formatInto(out, room, "%s.0", plain);
}

static void putKey(PageText* page, uint64_t id) {
    for (int k = 0; k < pageKeyCount; ++k)
        if (global_pageKeyId[k] == id) {
            putQuoted(page, pageKeyName[k]);
            putBytes(page, ": ", 2);
            return;
        }
    char hex[24];
    formatInto(hex, sizeof(hex), "%016llx", (unsigned long long)id);
    int known = 0;
    for (int k = 0; k < global_hexKeyCount; ++k)
        if (global_hexKeys[k].id == id) known = 1;
    if (!known) {
        if (global_hexKeyCount >= hexKeysMost) {
            page->failed = 1;
            return;
        }
        global_hexKeys[global_hexKeyCount].id = id;
        global_hexKeys[global_hexKeyCount].written = idOfName(hex);
        ++global_hexKeyCount;
    }
    putQuoted(page, hex);
    putBytes(page, ": ", 2);
}

static void putRow(PageText* page, const PageLayout* layout) {
    char depth[48], y[48];
    floatText(layout->startDepth - 0.5, depth, sizeof(depth));
    floatText(layout->startY, y, sizeof(y));
    char row[sizeof(rowFormat) + 320];
    if (!formatInto(row, sizeof(row), rowFormat, depth, rowGuid,
                    layout->startParent, y, rowSourceName, modeSettingName)) {
        page->failed = 1;
        return;
    }
    putWords(page, row);
}

static void putCollection(PageText* page, uint64_t collection, int depth,
                          const PageLayout* layout);

static void putValue(PageText* page, uint64_t value, unsigned char kind,
                     int depth, const PageLayout* layout) {
    char number[48];
    if (kind == documentNull) {
        putWords(page, "null");
    } else if (kind == documentNumber) {
        formatInto(number, sizeof(number), "%lld", (long long)value);
        putWords(page, number);
    } else if (kind == documentFloat) {
        float single = 0.0f;
        const uint32_t bits = (uint32_t)value;
        memcpy(&single, &bits, sizeof(single));
        floatText((double)single, number, sizeof(number));
        putWords(page, number);
    } else if (kind == documentTrueFalse) {
        putWords(page, (value & 0xFF) ? "true" : "false");
    } else if (kind == documentText) {
        char* text = (char*)malloc(documentTextMost);
        if (!text || !readText(value, text, documentTextMost)) page->failed = 1;
        else putQuoted(page, text);
        free(text);
    } else if (kind == documentArray || kind == documentObject) {
        putCollection(page, value, depth + 1, layout);
    } else {
        page->failed = 1;
    }
}

static void putCollection(PageText* page, uint64_t collection, int depth,
                          const PageLayout* layout) {
    unsigned char kind = 0;
    unsigned count = 0;
    uint64_t values = 0, kinds = 0, keys = 0;
    if (depth > documentDepthMost || !readByte(collection, &kind)
        || (kind != documentArray && kind != documentObject)
        || !readCollection(collection, &count, &values, &kinds, &keys)) {
        page->failed = 1;
        return;
    }
    const int isObject = kind == documentObject;
    const int isItems = collection == layout->items;
    putBytes(page, isObject ? "{" : "[", 1);
    for (unsigned i = 0; i < count && !page->failed; ++i) {
        if (i) putBytes(page, ", ", 2);
        if (isItems && (int)i == layout->startIndex && !layout->rowPresent) {
            putRow(page, layout);
            putBytes(page, ", ", 2);
        }
        uint64_t value = 0;
        unsigned char valueKind = 0;
        if (!readQword(values + 8ull * i, &value)
            || !readByte(kinds + i, &valueKind)) {
            page->failed = 1;
            break;
        }
        if (isObject) {
            uint64_t key = 0;
            if (!readQword(keys + 8ull * i, &key)) {
                page->failed = 1;
                break;
            }
            putKey(page, key);
            if (collection == layout->rowItem && key == global_sourceKeyId) {
                putQuoted(page, rowSourceName);
                continue;
            }
        }
        putValue(page, value, valueKind, depth, layout);
    }
    putBytes(page, isObject ? "}" : "]", 1);
}

static void sortMembers(uint64_t values, uint64_t kinds, uint64_t keys,
                        unsigned count) {
    for (unsigned i = 1; i < count; ++i) {
        for (unsigned j = i; j > 0; --j) {
            uint64_t keyBefore = 0, key = 0, valueBefore = 0, value = 0;
            unsigned char kindBefore = 0, kind = 0;
            if (!readQword(keys + 8ull * (j - 1), &keyBefore)
                || !readQword(keys + 8ull * j, &key) || keyBefore <= key)
                break;
            readQword(values + 8ull * (j - 1), &valueBefore);
            readQword(values + 8ull * j, &value);
            readByte(kinds + j - 1, &kindBefore);
            readByte(kinds + j, &kind);
            writeQword(keys + 8ull * (j - 1), key);
            writeQword(keys + 8ull * j, keyBefore);
            writeQword(values + 8ull * (j - 1), value);
            writeQword(values + 8ull * j, valueBefore);
            writeByte(kinds + j - 1, kind);
            writeByte(kinds + j, kindBefore);
        }
    }
}

static void restoreHexKeys(uint64_t collection, int depth) {
    unsigned char kind = 0;
    unsigned count = 0;
    uint64_t values = 0, kinds = 0, keys = 0;
    if (depth > documentDepthMost || !readByte(collection, &kind)
        || (kind != documentArray && kind != documentObject)
        || !readCollection(collection, &count, &values, &kinds, &keys))
        return;
    int changed = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (kind == documentObject) {
            uint64_t key = 0;
            if (readQword(keys + 8ull * i, &key))
                for (int k = 0; k < global_hexKeyCount; ++k)
                    if (global_hexKeys[k].written == key) {
                        writeQword(keys + 8ull * i, global_hexKeys[k].id);
                        changed = 1;
                        break;
                    }
        }
        uint64_t value = 0;
        unsigned char valueKind = 0;
        if (readQword(values + 8ull * i, &value) && readByte(kinds + i, &valueKind)
            && (valueKind == documentArray || valueKind == documentObject))
            restoreHexKeys(value, depth + 1);
    }
    if (changed && kind == documentObject) sortMembers(values, kinds, keys, count);
}

static uint64_t pageWithRow(uint64_t document) {
    const uint64_t file = widgetFileObject(document);
    if (!file) {
        pageFailed(saidPageNotRead, "the start page's document is not an array "
                                    "holding the page");
        return 0;
    }
    PageLayout layout;
    if (!examinePage(file, &layout)) {
        pageFailed(saidPageNotRead, "the start page's items could not be read");
        return 0;
    }
    if (layout.rowPresent
        && (global_game != AGAIN_GAME_PART_ONE || layout.rowSourceKept)) {
        InterlockedExchange(&global_rowAdded, 1);
        return 0;
    }
    if (!layout.rowPresent) layout.rowItem = 0;
    if (!layout.rowPresent && (layout.startIndex < 0 || !layout.startParent[0])) {
        pageFailed(saidPageNoStart, "START was not found on the start page");
        return 0;
    }
    if (global_pageRebuilds >= pageRebuildsMost) {
        pageFailed(saidPageRebuilds, "the start page was read more often than "
                                     "the plugin rebuilds it");
        return 0;
    }
    if (!engineMemoryScope()) {
        pageFailed(saidPageScope, "the game's memory scope was not live where "
                                  "the start page is read");
        return 0;
    }
    PageText page = { (char*)malloc(pageTextRoom), 0, pageTextRoom, 0 };
    if (!page.text) return 0;
    page.text[0] = 0;
    global_hexKeyCount = 0;
    putCollection(&page, file, 0, &layout);
    if (page.failed) {
        free(page.text);
        pageFailed(saidPageTooLarge, "the start page could not be written out "
                                     "with the row in it");
        return 0;
    }
    ++global_pageRebuilds;
    memset(global_parseSlot, 0, sizeof(global_parseSlot));
    int ok = 0;
    AGAIN_TRY {
        ((ParseDataFn)global_classicSites.parseData)(global_parseSlot, page.text,
                                                     (uint64_t)page.used, nullptr);
        ok = 1;
    } AGAIN_EXCEPT { ok = 0; }
    const uint64_t parsed = global_parseSlot[0];
    if (!ok || !parsed || !widgetFileObject(parsed)) {
        pageFailed(saidPageParse, "the start page with the row in it could "
                                  "not be parsed by the game");
        return 0;
    }
    restoreHexKeys(parsed, 0);
    InterlockedExchange(&global_rowAdded, 1);
    return parsed;
}

static void widgetFileRead(void* registers, void*) {
    if (!global_rowOffered) return;
    char name[160];
    if (!readText(loaderHookRegister(registers, LOADER_REGISTER_R8), name,
                  sizeof(name)))
        return;
    char* extension = strrchr(name, '.');
    if (extension && _stricmp(extension, ".widget") == 0) *extension = 0;
    if (_stricmp(name, newGamePageName) != 0) return;
    if (InterlockedCompareExchange(&global_pageBusy, 1, 0) != 0) return;
    const uint64_t document =
        pageWithRow(loaderHookRegister(registers, LOADER_REGISTER_R9));
    if (document) loaderHookSetRegister(registers, LOADER_REGISTER_R9, document);
    InterlockedExchange(&global_pageBusy, 0);
}


static uint64_t      global_rowSettingId = 0;
static uint64_t      global_offTextId = 0;
static uint64_t      global_classicTextId = 0;
static volatile LONG global_rowRefillDue = 0;
static int           global_rowSaid = 0;
static volatile LONG global_rowOverridden = 0;

static unsigned rowFirstChoice(void) {
    return global_rowKind == rowKindButton ? choiceClassic : choiceOff;
}

static unsigned rowHighestPosition(void) {
    return choiceFullLoadout - rowFirstChoice();
}

static void writeRowOpening(void) {
    if (!writeDword(global_classicSites.rowChoice, rowFirstChoice())) {
        if (!global_rowSaid)
            writeLog("the New Game+ Mode row's opening choice could not be "
                     "written, so the row may open on the last choice made "
                     "in this run");
        global_rowSaid = 1;
        return;
    }
    InterlockedExchange(&global_rowRefillDue, 1);
}

static unsigned rowPosition(void) {
    const unsigned first = rowFirstChoice();
    unsigned value = 0;
    if (!readDword(global_classicSites.rowChoice, &value) || value < first
        || value > choiceFullLoadout) {
        value = first;
        writeDword(global_classicSites.rowChoice, value);
    }
    return value - first;
}

static void rowKindDecided(uint64_t root) {
    startChoiceDropped();
    const NewGamePlusLayout* layout = global_newGamePlusLayout;
    const int two = global_game == AGAIN_GAME_PART_TWO;
    unsigned mode = 0, chapter = 0;
    LONG kind = rowKindHidden;
    if (readDword(root + layout->rootMode, &mode)
        && readDword(root + layout->rootChapter, &chapter)) {
        const int overridden = global_rowOverridden && global_newGamePlusPlaced
                            && newGamePlusStoryNow() != AGAIN_NOT_HANDLED;
        const int shownByGame = two && mode && modeNow() != AGAIN_MODE_ENCOUNTERS;
        if (global_rowAdded && selectStartNow(root, layout) && (overridden || shownByGame))
            kind = rowKindSelect;
        else if (two && mode && (int)chapter < 0)
            kind = rowKindButton;
    }
    InterlockedExchange(&global_rowKind, kind);
    if (kind != rowKindHidden) writeRowOpening();
}

static void accessPagePushed(void* registers, void*) {
    if (!global_classicOffered) return;
    rowKindDecided(loaderHookRegister(registers, LOADER_REGISTER_R15));
}

static void rowPagePushed(void* registers, void*) {
    if (!global_rowOffered
        || (uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RDX) != AGAIN_START_STEP)
        return;
    rowKindDecided(loaderHookRegister(registers, LOADER_REGISTER_RCX));
}

static void rowHiddenAsked(void* registers, void*) {
    if (global_rowKind != rowKindSelect
        || loaderHookRegister(registers, LOADER_REGISTER_RCX) != global_rowSettingId)
        return;
    loaderHookSetRegister(registers, LOADER_REGISTER_RCX, 0);
}

static void rowTextsChosen(void* registers, void*) {
    if (!global_rowOffered || global_rowKind != rowKindSelect) return;
    uint64_t id = 0, classic = 0, fullLoadout = 0;
    const uint64_t first = loaderHookRegister(registers, LOADER_REGISTER_RBP)
                         - partOneOptionTextBelowRbp;
    if (!readQword(loaderHookRegister(registers, LOADER_REGISTER_R14) + sourceIdAt, &id)
        || id != global_rowSettingId || !readQword(first, &classic)
        || !readQword(first + 8, &fullLoadout))
        return;
    writeQword(first + 16, fullLoadout);
    writeQword(first + 8, classic);
    writeQword(first, global_offTextId);
}

static void rowRangeAsked(void* registers, void*) {
    if (!global_rowOffered || global_rowKind != rowKindSelect) return;
    writeDword(loaderHookRegister(registers, LOADER_REGISTER_RSI), rowHighestPosition());
    loaderHookSetRegister(registers, LOADER_REGISTER_RAX, rowPosition());
}

static void boxFlagChosen(void* registers, void*) {
    const unsigned choice = (unsigned)global_startChoice;
    if (!global_rowOffered || global_rowKind != rowKindSelect || !global_startSelect
        || choice < choiceOff || choice > choiceFullLoadout)
        return;
    const uint64_t flag = loaderHookRegister(registers, LOADER_REGISTER_R8);
    loaderHookSetRegister(registers, LOADER_REGISTER_R8,
                          (flag & ~0xFFull) | (choice != choiceOff ? 1u : 0u));
}

static void moderateStored(void*, void*) {
    if (!global_classicOffered || global_rowKind == rowKindHidden) return;
    writeRowOpening();
}

static void componentSourceRead(void* registers, void*) {
    if (!global_rowRefillDue) return;
    const uint64_t source = loaderHookRegister(registers, LOADER_REGISTER_RAX);
    uint64_t id = 0;
    if (!readQword(source + sourceIdAt, &id) || id != global_rowSettingId)
        return;
    if (writeByte(source + sourceChangedAt, 1))
        InterlockedExchange(&global_rowRefillDue, 0);
}

static void optionTextsWritten(void* registers, void*) {
    if (!global_classicOffered) return;
    const uint64_t first = loaderHookRegister(registers, LOADER_REGISTER_RBP)
                         - firstOptionTextBelowRbp;
    if (global_rowKind == rowKindButton) {
        writeQword(first, global_classicTextId);
        writeQword(first + 8, global_classicSites.fullLoadoutText);
        writeQword(first + 16, global_classicSites.fullLoadoutText);
    } else {
        writeQword(first, global_offTextId);
        writeQword(first + 8, global_classicTextId);
        writeQword(first + 16, global_classicSites.fullLoadoutText);
    }
}

static void rowRangeAnswered(void* registers, void*) {
    if (!global_classicOffered) return;
    writeDword(loaderHookRegister(registers, LOADER_REGISTER_R14),
               rowHighestPosition());
    writeDword(loaderHookRegister(registers, LOADER_REGISTER_RSI),
               rowPosition());
}

static void rowPositionAnswered(void* registers, void*) {
    if (!global_classicOffered) return;
    loaderHookSetRegister(registers, LOADER_REGISTER_RAX, rowPosition());
}

static void rowMoved(void* registers, void*) {
    if (!global_classicOffered) return;
    const int position =
        (int)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_RSI);
    const unsigned highest = rowHighestPosition();
    const unsigned kept = position < 0 ? 0
                        : (unsigned)position > highest ? highest
                        : (unsigned)position;
    writeDword(global_classicSites.rowChoice, rowFirstChoice() + kept);
}


static int           global_startSaid = 0;
static int           global_rowChoiceSaid = 0;
static volatile LONG global_loadFinished = 0;
static volatile LONG global_foundForgetDue = 0;


static void rowChoiceTaken(uint64_t root) {
    const LONG kind = global_rowKind;
    const int two = global_game == AGAIN_GAME_PART_TWO;
    unsigned row = 0, mode = 0;
    const int read = global_rowAdded && readDword(global_classicSites.rowChoice, &row);
    unsigned choice = choiceNone;
    if (kind == rowKindSelect) {
        choice = read && row >= choiceOff && row <= choiceFullLoadout ? row : choiceOff;
        if (choice != row && !global_rowChoiceSaid) {
            global_rowChoiceSaid = 1;
            writeLog("the New Game+ Mode row's choice could not be read at START, so the "
                     "select start is made as OFF");
        }
    } else if (kind == rowKindButton) {
        choice = read && (row == choiceOff || row == choiceClassic) ? row : choiceFullLoadout;
    }
    InterlockedExchange(&global_startChoice, (LONG)choice);
    InterlockedExchange(&global_startSelect, kind == rowKindSelect);
    if (choice == choiceNone) return;
    const unsigned written = kind != rowKindSelect ? AGAIN_PART_TWO_NEW_GAME_PLUS
                           : two ? (choice == choiceOff ? 0u : AGAIN_PART_TWO_NEW_GAME_PLUS)
                           : choice - choiceOff;
    const uint64_t field = root + global_newGamePlusLayout->rootMode;
    if ((!readDword(field, &mode) || mode != written) && !writeDword(field, written)
        && !global_startSaid) {
        global_startSaid = 1;
        writeLog("RootGame's New Game Plus mode could not be written, "
                 "so a New Game Plus start may not be the one the row chose");
    }
}

static void startPressed(void* registers, void*) {
    if (!global_classicOffered) return;
    rowChoiceTaken(loaderHookRegister(registers, LOADER_REGISTER_RDI));
}

static int heldNewGamePlus(const SnapshotLayout* layout) {
    const uint64_t info = gameInfoNow();
    unsigned held = 0;
    return info && readDword(info + layout->newGamePlusAt, &held) && held > 0
        && held < layout->newGamePlusModes;
}

static void startMade(void* registers, void*) {
    if (!global_classicOffered) return;
    const uint64_t rootGame = loaderHookRegister(registers, LOADER_REGISTER_RSI);
    unsigned kind = 0;
    if (!readDword(rootGame + partTwoSaveLayout.rootKind, &kind)
        || kind != AGAIN_KIND_NO_LOOKUP)
        return;
    InterlockedExchange(&global_loadFinished, 0);
    InterlockedExchange(&global_foundForgetDue, 1);
    const unsigned choice = (unsigned)InterlockedExchange(&global_startChoice,
                                                          (LONG)choiceNone);
    const LONG select = InterlockedExchange(&global_startSelect, 0);
    InterlockedExchange(&global_playthroughClassic, choice == choiceClassic);
    InterlockedExchange(&global_offRecordsDue,
                        choice == choiceOff && heldNewGamePlus(&partTwoSnapshotLayout));
    const uint64_t info = gameInfoNow();
    if (select && (choice == choiceClassic || choice == choiceFullLoadout)) {
        if (!info
            || !writeDword(info + partTwoSnapshotLayout.newGamePlusAt,
                           AGAIN_PART_TWO_NEW_GAME_PLUS))
            writeLog("a select start chosen %s could not be made New Game Plus, so it may "
                     "start as a game that is not New Game Plus",
                     choice == choiceClassic ? "CLASSIC" : "FULL LOADOUT");
        return;
    }
    if (choice != choiceOff) return;
    if (!writeDword(rootGame + partTwoNewGamePlusLayout.rootMode, 0) || !info
        || !writeDword(info + partTwoSnapshotLayout.newGamePlusAt, 0)
        || !writeDword(info + gameInfoPreorderBonus, 1)
        || !writeDword(info + gameInfoDeluxeBonus, 1))
        writeLog("a start chosen OFF could not be made a game that is "
                 "not New Game Plus, so it may start as New Game Plus");
}

static void selectModeWritten(unsigned create, int story) {
    const SnapshotLayout* layout = &partOneSnapshotLayout;
    const unsigned choice = (unsigned)InterlockedExchange(&global_startChoice,
                                                          (LONG)choiceNone);
    const LONG select = InterlockedExchange(&global_startSelect, 0);
    InterlockedExchange(&global_offRecordsDue, 0);
    if (create != AGAIN_CREATE_CHAPTER_SELECT || !select || !newGamePlusStory(story)
        || choice < choiceOff || choice > choiceFullLoadout)
        return;
    InterlockedExchange(&global_offRecordsDue,
                        choice == choiceOff && heldNewGamePlus(layout));
    const uint64_t info = gameInfoNow();
    if (!info || !writeDword(info + layout->newGamePlusAt, choice - choiceOff))
        writeLog("the New Game Plus mode chosen on the start page could not be written for the "
                 "select start, so it may not start in that mode");
}

static int newGamePlusShown(uint64_t rootGame) {
    const unsigned choice = (unsigned)global_startChoice;
    unsigned mode = 0;
    if (choice < choiceOff || choice > choiceFullLoadout
        || !readDword(rootGame + partTwoNewGamePlusLayout.rootMode, &mode) || !mode)
        return -1;
    return choice != choiceOff;
}

static void confirmBoxFlagged(void* registers, void*) {
    if (!global_classicOffered) return;
    const int shown = newGamePlusShown(
        loaderHookRegister(registers, LOADER_REGISTER_R15));
    if (shown >= 0)
        loaderHookSetRegister(registers, LOADER_REGISTER_R14, (uint64_t)shown);
}

static void groundedTitleFlagged(void* registers, void*) {
    if (!global_classicOffered) return;
    const int shown = newGamePlusShown(
        loaderHookRegister(registers, LOADER_REGISTER_R15));
    if (shown < 0) return;
    const uint64_t rbx = loaderHookRegister(registers, LOADER_REGISTER_RBX);
    loaderHookSetRegister(registers, LOADER_REGISTER_RBX,
                          (rbx & ~0xFFull) | (uint64_t)shown);
}

static void groundedBodyChosen(void* registers, void*) {
    if (!global_classicOffered) return;
    if (newGamePlusShown(loaderHookRegister(registers, LOADER_REGISTER_R15))
        != 0)
        return;
    loaderHookSetRegister(registers, LOADER_REGISTER_RBX,
                          loaderHookRegister(registers, LOADER_REGISTER_RAX));
}

#define AGAIN_PART_ONE_DROP_RESTORE_CALL 0x06
#define AGAIN_PART_ONE_TABLE_READ        0x2B
#define AGAIN_PART_ONE_TABLE_COUNT       0x14
#define AGAIN_PART_ONE_EMPTY_TRIM_CALL   0x0A
#define AGAIN_PART_ONE_EMPTY_LISTS       0x13
#define AGAIN_PART_ONE_EMPTY_LIST_STRIDE 0x21
#define AGAIN_PART_ONE_EMPTY_LIST_COUNT  0x28
#define AGAIN_PART_ONE_TRIM_BITS         0x5E
#define AGAIN_PART_ONE_TRIM_BITS_FIRST   0x04
#define AGAIN_PART_ONE_TRIM_BITS_STRIDE  0x14
#define AGAIN_PART_ONE_TRIM_BITS_STORE   0x0C
#define AGAIN_DROP_BIT_SETS_MOST         3
#define AGAIN_UPGRADE_PAIRS_BYTES        0x100

static const char* const partOneDropStartCode = "4C 8B 46 48 8B 0E";
static const char* const partOneTableReadCode =
    "48 8B 15 ?? ?? ?? ?? 49 8B D8 45 33 F6 89 4C 24 30 44 8B 82 ?? ?? ?? ?? 45 85 C0 74";
static const char* const partOneRecordsEmptyPattern =
    "48 8B 15 ?? ?? ?? ?? 48 03 D3 E8 ?? ?? ?? ?? 49 8B CC BA ?? 00 00 00 48 8B 05 ?? ?? ?? ?? 48 "
    "8D 89 ?? ?? 00 00 83 A4 01 ?? ?? ?? ?? 00 48 83 EA 01 75 E4";
static const char* const partOneTrimBitsCode =
    "49 8B 84 D6 ?? ?? ?? ?? 48 0F B3 C8 49 89 84 D6 ?? ?? ?? ?? 49 8B 84 D6 ?? ?? ?? ?? 48 0F B3 "
    "C8 49 89 84 D6 ?? ?? ?? ?? 49 8B 84 D6 ?? ?? ?? ?? 48 0F B3 C8 49 89 84 D6";

struct RecordDropSites {
    uint64_t            start;
    uint64_t            done;
    unsigned            copyBytes;
    unsigned            recordBytes;
    const RecordLayout* recordLayout;
    int                 bitSets;
    unsigned            bitsAt[AGAIN_DROP_BIT_SETS_MOST];
    unsigned            bitsBytes[AGAIN_DROP_BIT_SETS_MOST];
    unsigned            listCountAt[collectibleLists];
};

static RecordDropSites global_recordDropSites = {};
static volatile LONG   global_recordDropPlaced = 0;
static volatile LONG   global_offRecordsClear = 0;
static int             global_recordsSaid = 0;

static const int saidRecords = 1;
static const int saidCollectibles = 2;

static void recordsFailed(int which, const char* what) {
    if (global_recordsSaid & which) return;
    global_recordsSaid |= which;
    writeLog("%s, so a Chapter Select start chosen OFF may keep %s",
             what, which == saidCollectibles
                       ? "the collectibles found in the New Game Plus "
                         "playthrough"
                       : "the New Game Plus playthrough's records, its "
                         "skills and weapon upgrades");
}

static int zeroGameBytes(uint64_t address, size_t length) {
    static const uint8_t zeros[0x200] = { 0 };
    return length <= sizeof(zeros) && copyToGame(address, zeros, length);
}

static void lookupStarting(void* registers, void*) {
    if (!global_recordDropPlaced) return;
    const uint64_t request = loaderHookRegister(registers, LOADER_REGISTER_RSI);
    unsigned type = 0;
    if (!readDword(request + AGAIN_REQUEST_TYPE, &type) || type != AGAIN_CREATE_CHAPTER_SELECT
        || !InterlockedExchange(&global_offRecordsDue, 0))
        return;
    const unsigned countAt = global_newGamePlusLayout->recordCount;
    uint64_t table = 0;
    if (!readQword(recordStoreAt(), &table) || !table
        || !zeroGameBytes(table + countAt - storeRecordWordsBytes, storeRecordWordsBytes)
        || !writeDword(table + countAt, 0)) {
        recordsFailed(saidRecords, "the chapter records could not be emptied");
        return;
    }
    InterlockedExchange(&global_offRecordsClear, 1);
}

static int emptyUpgradeRecords(uint64_t gameplay) {
    const RecordDropSites* d = &global_recordDropSites;
    const RecordLayout* r = d->recordLayout;
    int ok = 1;
    for (int c = 0; ok && c < AGAIN_SNAPSHOT_COPIES_WRITTEN; ++c)
        for (int k = 0; ok && k < AGAIN_CHARACTERS; ++k) {
            const uint64_t record = gameplay + (uint64_t)c * d->copyBytes
                                  + (uint64_t)k * d->recordBytes;
            for (int list = 0; ok && list < AGAIN_RECORD_BLOCKS; ++list)
                ok = zeroGameBytes(record + r->weaponUpgradesAt
                                       + (uint64_t)list * r->weaponUpgradeBytes,
                                   AGAIN_UPGRADE_PAIRS_BYTES)
                  && zeroGameBytes(record + r->skillsAt + (uint64_t)list * r->skillBytes,
                                   r->skillBytes);
        }
    return ok;
}

static int emptyCollectibleRecords(uint64_t gameplay) {
    const RecordDropSites* d = &global_recordDropSites;
    int ok = 1;
    for (int c = 0; ok && c < AGAIN_COPIES; ++c) {
        const uint64_t copy = gameplay + (uint64_t)c * d->copyBytes;
        for (int b = 0; ok && b < d->bitSets; ++b)
            ok = zeroGameBytes(copy + d->bitsAt[b], d->bitsBytes[b]);
        for (int l = 0; ok && l < collectibleLists; ++l)
            ok = writeDword(copy + d->listCountAt[l], 0);
    }
    return ok;
}

static void lookupDone(void*, void*) {
    if (!InterlockedExchange(&global_offRecordsClear, 0)) return;
    uint64_t gameplay = 0;
    const int read = readQword(global_gameSaveAt + AGAIN_CHECKPOINT_GAMEPLAY, &gameplay)
                  && gameplay;
    if (!read || !emptyUpgradeRecords(gameplay))
        recordsFailed(saidRecords, "the chapter's skills and weapon upgrades could not be "
                                   "emptied");
    if (global_recordDropSites.bitSets && (!read || !emptyCollectibleRecords(gameplay)))
        recordsFailed(saidCollectibles, "the collectibles found could not be emptied");
}

static void findPartOneRecordDrop(const ParsedPattern* join, const ParsedPattern* empty,
                                  RecordDropSites* d, char* missed, size_t room) {
    memset(d, 0, sizeof(*d));
    missed[0] = 0;
    d->copyBytes = partOneSnapshotLayout.partBytes[AGAIN_SNAPSHOT_GAMEPLAY];
    d->recordBytes = partOneSnapshotLayout.recordBytes;
    d->recordLayout = &partOneRecordLayout;
    const uint64_t gameplayAt = global_gameSaveAt + AGAIN_CHECKPOINT_GAMEPLAY;
    const uint64_t place = onlyPlace(join);
    const uint64_t restore = place ? callTarget(place + AGAIN_PART_ONE_DROP_RESTORE_CALL) : 0;
    const uint64_t read = restore ? restore + AGAIN_PART_ONE_TABLE_READ : 0;
    if (!global_gameSaveAt || !restore || !siteUsable(place, partOneDropStartCode, 6)
        || !siteUsable(place + AGAIN_PART_ONE_JOIN_SITE, partOneCreateJoinCode, 5)
        || !codeMatches(read, partOneTableReadCode)
        || ripTarget(read, 3, 7) != recordStoreAt()
        || !codeDwordIs(read + AGAIN_PART_ONE_TABLE_COUNT, partOneNewGamePlusLayout.recordCount))
        addToList(missed, room, "the creation's lookup of the chapter's records");
    else {
        d->start = place;
        d->done = place + AGAIN_PART_ONE_JOIN_SITE;
    }
    const uint64_t at = onlyPlace(empty);
    const uint64_t trim = at ? callTarget(at + AGAIN_PART_ONE_EMPTY_TRIM_CALL) : 0;
    unsigned char lists = 0;
    unsigned stride = 0, count = 0;
    int found = at && restore && trim && functionStartBefore(at) == restore
             && ripTarget(at, 3, 7) == gameplayAt
             && readGameBytes(at + AGAIN_PART_ONE_EMPTY_LISTS, &lists, 1)
             && lists == collectibleLists
             && readGameBytes(at + AGAIN_PART_ONE_EMPTY_LIST_STRIDE, &stride, sizeof(stride))
             && readGameBytes(at + AGAIN_PART_ONE_EMPTY_LIST_COUNT, &count, sizeof(count))
             && codeMatches(trim + AGAIN_PART_ONE_TRIM_BITS, partOneTrimBitsCode);
    for (int l = 0; found && l < collectibleLists; ++l) {
        d->listCountAt[l] = count + stride * (unsigned)(l + 1);
        found = d->listCountAt[l] + sizeof(uint32_t) <= d->copyBytes;
    }
    for (int b = 0; found && b < AGAIN_DROP_BIT_SETS_MOST; ++b) {
        const uint64_t load = trim + AGAIN_PART_ONE_TRIM_BITS + AGAIN_PART_ONE_TRIM_BITS_FIRST
                            + (uint64_t)b * AGAIN_PART_ONE_TRIM_BITS_STRIDE;
        unsigned bits = 0, stored = 0;
        found = readGameBytes(load, &bits, sizeof(bits))
             && readGameBytes(load + AGAIN_PART_ONE_TRIM_BITS_STORE, &stored, sizeof(stored))
             && bits == stored && bits < d->copyBytes;
        d->bitsAt[b] = bits;
        d->bitsBytes[b] = d->copyBytes - bits < collectibleBitsBytes
                        ? d->copyBytes - bits : collectibleBitsBytes;
    }
    d->bitSets = found ? AGAIN_DROP_BIT_SETS_MOST : 0;
    if (!found) addToList(missed, room, "the creation's emptying of the collectibles found");
}

static void installRecordDrop(const RecordDropSites* d, const char* missed) {
    static const char* const off = "a select start chosen OFF keeps the New Game Plus "
                                   "playthrough's records, its skills and weapon upgrades";
    if (!d->start) {
        writeLog("%s, since %s were not found as expected", off, missed);
        return;
    }
    if (!d->bitSets)
        writeLog("a select start chosen OFF keeps the collectibles found in the New Game Plus "
                 "playthrough, since %s were not found as expected", missed);
    global_recordDropSites = *d;
    if (!loaderHookAddress("IWouldDoItAllOverAgain_RecordsLookupStart", d->start,
                           lookupStarting, nullptr)
        || !loaderHookAddress("IWouldDoItAllOverAgain_RecordsLookupDone", d->done, lookupDone,
                              nullptr)) {
        writeLog("%s, since the loader refused a hook on the creation's lookup of the chapter's "
                 "records", off);
        return;
    }
    InterlockedExchange(&global_recordDropPlaced, 1);
}

static void headerWritten(void* registers, void* user) {
    if (!global_playthroughClassic) return;
    const int which = (int)(intptr_t)user;
    if ((unsigned)loaderHookRegister(registers, which) == AGAIN_PART_TWO_NEW_GAME_PLUS)
        loaderHookSetRegister(registers, which, 0);
}


static const char* const playtimeNewGamePlusName = "SAVEINFO_PLAYTIME_PS4_NGPLUS";
static const char* const playtimeFullLoadoutName =
    "SAVEINFO_PLAYTIME_PS4_NGPLUS_ALT";
static const char* const playtimeClassicName =
    "SAVEINFO_PLAYTIME_PS4_NGPLUS_CLASSIC";
static const char classicPlaytimeText[] = "New Game+ (Classic) ([TIME])";
static const char* const descriptionClassicName =
    "MENU_NGP_DESCRIPTION_CLASSIC";
static const char classicDescriptionText[] =
    "Play through the game again with all upgrades obtained in a previous "
    "playthrough.\n\nThere are two New Game+ Modes. <font face=\"default\" "
    "color=\"t2-menu-description-bold\">FULL LOADOUT</font> carries over all "
    "weapons and recipes, unlocking them early in the game. In <font "
    "face=\"default\" color=\"t2-menu-description-bold\">CLASSIC</font>, they "
    "are unlocked on normal progression.";
static const char* const modeDescriptionName = "MENU_NGP_MODE_DESCR";
static const char modeDescriptionText[] =
    "Determines which inventory items are carried over in New Game+. This "
    "setting can only be changed when starting a new game.\n\n<font "
    "face=\"default\" color=\"t2-menu-description-bold\">FULL LOADOUT</font>: "
    "Play through the game again with all of the upgrades and equipment "
    "obtained from a previous playthrough. Upgrades and crafting recipes "
    "will be available from the start of the game. Weapons will become "
    "available upon Ellie's arrival in Seattle.\n\n<font face=\"default\" "
    "color=\"t2-menu-description-bold\">CLASSIC</font>: Only upgrades carry "
    "over from a previous playthrough. Weapons and recipes unlock on "
    "progression.";
static const char* const timeLineCallCode = "41 B8 03 00 00 00 8B 55 80 E8";
static const int timeLineCallAt = 0x0A;
static const unsigned timeLineKind = 3;
static const unsigned headerKindAt = 0x00;
static const unsigned headerFlagsAt = 0x06;
static const unsigned headerTimeAt = 0x08;
static const unsigned headerKindPlaythrough = 3;

typedef uint64_t (*TimeLineFn)(uint64_t textId, unsigned number,
                               unsigned kind);

static uint64_t global_playtimeNewGamePlusId = 0;
static uint64_t global_playtimeFullLoadoutId = 0;
static uint64_t global_playtimeClassicId = 0;
static uint64_t global_descriptionClassicId = 0;
static uint64_t global_modeDescriptionId = 0;
static int      global_cardSaid = 0;

static void saveListTextPicked(void* registers, void*) {
    const unsigned flags =
        (unsigned)loaderHookRegister(registers, LOADER_REGISTER_RDX) & 0xFFu;
    if (!(flags & AGAIN_NEW_GAME_PLUS_BIT)
        || loaderHookRegister(registers, LOADER_REGISTER_RAX)
               != global_playtimeNewGamePlusId)
        return;
    loaderHookSetRegister(registers, LOADER_REGISTER_RAX,
                          (flags & AGAIN_FULL_LOADOUT_BIT)
                              ? global_playtimeFullLoadoutId
                              : global_playtimeClassicId);
}

static void textAnswered(void* registers, void*) {
    if (loaderHookRegister(registers, LOADER_REGISTER_RAX)) return;
    const uint64_t id = loaderHookRegister(registers, LOADER_REGISTER_RCX);
    const char* const text =
        id == global_playtimeClassicId ? classicPlaytimeText
        : id == global_descriptionClassicId ? classicDescriptionText
        : id == global_modeDescriptionId ? modeDescriptionText
        : nullptr;
    if (text)
        loaderHookSetRegister(registers, LOADER_REGISTER_RAX,
                              (uint64_t)(uintptr_t)text);
}

static void descriptionChosen(void* registers, void*) {
    loaderHookSetRegister(registers, LOADER_REGISTER_R8,
                          global_descriptionClassicId);
}

static void cardTimeChosen(void* registers, void*) {
    if ((int)(uint32_t)loaderHookRegister(registers, LOADER_REGISTER_R12) < 2)
        return;
    const uint64_t header = gameStackOf(registers) + global_classicSites.cardHeader;
    unsigned char kind = 0, flags = 0;
    unsigned seconds = 0;
    if (!readByte(header + headerKindAt, &kind) || kind < headerKindPlaythrough
        || !readByte(header + headerFlagsAt, &flags)
        || (flags & (AGAIN_NEW_GAME_PLUS_BIT | AGAIN_FULL_LOADOUT_BIT))
               != AGAIN_NEW_GAME_PLUS_BIT
        || !readDword(header + headerTimeAt, &seconds))
        return;
    uint64_t line = 0;
    AGAIN_TRY {
        line = ((TimeLineFn)global_classicSites.timeLine)(global_playtimeClassicId,
                                                          seconds, timeLineKind);
    } AGAIN_EXCEPT { line = 0; }
    if (line) {
        loaderHookSetRegister(registers, LOADER_REGISTER_R14, line);
    } else if (!global_cardSaid) {
        global_cardSaid = 1;
        writeLog("the play-time line of a Classic save's card could not "
                 "be made, so the card shows New Game+ (...) as without the "
                 "plugin");
    }
}


static volatile LONG global_loadStory = -1;
static volatile LONG global_loadSlot = -1;
static volatile LONG global_loadedSlot = -1;
static SRWLOCK       global_loadedLock = SRWLOCK_INIT;
static char          global_loadedFolder[AGAIN_WORKER_NAME_BYTES];
static int           global_loadSaid = 0;

static const int saidTagFolder = 1;
static const int saidTagSavedata = 2;
static const int saidTagParams = 4;

static void tagFailed(int which, const char* what) {
    if (global_loadSaid & which) return;
    global_loadSaid |= which;
    writeLog("%s, so the playthrough stays %s until a save whose tag is "
             "read is loaded", what,
             global_playthroughClassic ? "Classic" : "Full Loadout");
}

static int folderNameUsable(const char* name) {
    if (!name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return 0;
    for (const char* at = name; *at; ++at)
        if (*at < '!' || *at > '~' || strchr("\\/:*?\"<>|", *at)) return 0;
    return 1;
}

static void loadStarting(void* registers, void*) {
    if ((unsigned)loaderHookRegister(registers, LOADER_REGISTER_RDX) != AGAIN_JOB_LOAD)
        return;
    unsigned story = 0xFFFFFFFFu;
    readDword(loaderHookRegister(registers, LOADER_REGISTER_R8), &story);
    InterlockedExchange(&global_loadStory, (LONG)story);
    InterlockedExchange(&global_loadSlot,
                        (LONG)(uint32_t)loaderHookRegister(registers,
                                                           LOADER_REGISTER_R9));
}

static void saveLoaded(void* registers, void*) {
    const uint64_t saver = loaderHookRegister(registers, LOADER_REGISTER_RDI);
    const unsigned slot =
        (unsigned)loaderHookRegister(registers, LOADER_REGISTER_R13);
    unsigned kind = 0;
    if (!readDword(saver + saverKindAt, &kind) || kind != saverKindGame) return;
    uint64_t worker = 0;
    unsigned state = 0, workerSlot = 0;
    char folder[AGAIN_WORKER_NAME_BYTES] = {};
    if (!readQword(saver + saverWorkerAt, &worker)
        || !readDword(worker + AGAIN_WORKER_STATE, &state) || state != AGAIN_WORKER_FINISHED
        || !readDword(worker + AGAIN_WORKER_SLOT, &workerSlot) || workerSlot != slot
        || !readMemory(worker + AGAIN_WORKER_NAME, folder, sizeof(folder))
        || !memchr(folder, 0, sizeof(folder)) || !folderNameUsable(folder))
        folder[0] = 0;
    AcquireSRWLockExclusive(&global_loadedLock);
    memcpy(global_loadedFolder, folder, sizeof(folder));
    ReleaseSRWLockExclusive(&global_loadedLock);
    InterlockedExchange(&global_loadedSlot, (LONG)slot);
    InterlockedExchange(&global_loadFinished, 1);
}

static void forgetFoundRequirements(void);

static void readLoadedTag(void) {
    if (!InterlockedExchange(&global_loadFinished, 0)) return;
    char folder[AGAIN_WORKER_NAME_BYTES];
    AcquireSRWLockShared(&global_loadedLock);
    memcpy(folder, global_loadedFolder, sizeof(folder));
    ReleaseSRWLockShared(&global_loadedLock);
    const int slot = (int)global_loadedSlot;
    const int story = global_loadSlot == slot ? (int)global_loadStory : 0;
    if (story < 0 || story >= AGAIN_STORIES || slot < 0 || slot > AGAIN_AUTOSAVE_ENTRY)
        return;
    if (!folder[0]) {
        tagFailed(saidTagFolder, "the folder of the save loaded could not be "
                                 "read from the game's save worker");
        return;
    }
    char savedata[AGAIN_SAVEDATA_TEXT_BYTES];
    wchar_t root[AGAIN_PATH_CHARACTERS], path[AGAIN_PATH_CHARACTERS];
    if (!readText(global_savedataTextAt, savedata, sizeof(savedata)) || !savedata[0]
        || !windowsPathOf(savedata, root, AGAIN_PATH_CHARACTERS)
        || !savePathOf(root, folder, nullptr, path)) {
        tagFailed(saidTagSavedata, "the game's savedata folder could not be "
                                   "read as a path");
        return;
    }
    unsigned code = 0;
    char saveName[AGAIN_SAVE_NAME_BYTES];
    if (!readParamsCode(path, &code, saveName, sizeof(saveName))) {
        char what[128];
        formatInto(what, sizeof(what), "the tag of the save loaded (%s) could "
                   "not be read from its params.json", folder);
        tagFailed(saidTagParams, what);
        return;
    }
    InterlockedExchange(&global_playthroughClassic,
                        (code & AGAIN_NEW_GAME_PLUS_BIT) && !(code & AGAIN_FULL_LOADOUT_BIT));
    forgetFoundRequirements();
}

static int readSet(uint64_t record, int set, uint8_t* entries,
                   unsigned* count) {
    const uint64_t at = record + partTwoRecordLayout.setsAt + (uint64_t)set * AGAIN_SET_BYTES;
    return readDword(at + AGAIN_SET_COUNT_AT, count) && *count <= AGAIN_SET_ENTRIES_MOST
        && readMemory(at, entries, (size_t)AGAIN_SET_ENTRIES_MOST * AGAIN_SET_ENTRY_BYTES);
}

static int setHoldsData(uint64_t record, int set) {
    unsigned char holds = 0;
    return readByte(record + partTwoRecordLayout.setHeldAt + (uint64_t)set, &holds) && holds;
}

static int setHoldsOnlyKept(uint64_t record, int set) {
    uint8_t entries[AGAIN_SET_ENTRIES_MOST * AGAIN_SET_ENTRY_BYTES];
    unsigned count = 0;
    if (!readSet(record, set, entries, &count)) return 0;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t item = 0;
        memcpy(&item, entries + (size_t)i * AGAIN_SET_ENTRY_BYTES, sizeof(item));
        if (!keptAtStart(item)) return 0;
    }
    return 1;
}

static void reduceMainSet(uint64_t record) {
    const RecordLayout* r = &partTwoRecordLayout;
    uint8_t entries[AGAIN_SET_ENTRIES_MOST * AGAIN_SET_ENTRY_BYTES];
    unsigned count = 0;
    if (!readSet(record, mainSet, entries, &count)) {
        writeLog("a player record's main-story set could not be read, "
                 "so it was left as Full Loadout leaves it");
        return;
    }
    unsigned kept = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t item = 0;
        memcpy(&item, entries + (size_t)i * AGAIN_SET_ENTRY_BYTES, sizeof(item));
        if (!keptAtStart(item)) continue;
        if (kept != i)
            memmove(entries + (size_t)kept * AGAIN_SET_ENTRY_BYTES,
                    entries + (size_t)i * AGAIN_SET_ENTRY_BYTES, AGAIN_SET_ENTRY_BYTES);
        ++kept;
    }
    memset(entries + (size_t)kept * AGAIN_SET_ENTRY_BYTES, 0,
           (size_t)(AGAIN_SET_ENTRIES_MOST - kept) * AGAIN_SET_ENTRY_BYTES);
    const uint64_t set = record + r->setsAt + (uint64_t)mainSet * AGAIN_SET_BYTES;
    if (!copyToGame(set, entries, (size_t)AGAIN_SET_ENTRIES_MOST * AGAIN_SET_ENTRY_BYTES)
        || !writeDword(set + AGAIN_SET_COUNT_AT, kept)
        || !zeroGameBytes(record + r->meleeWeaponsAt + (uint64_t)mainSet * r->meleeWeaponBytes,
                          r->meleeWeaponBytes))
        writeLog("a player record's main-story set could not be "
                 "written, so it may hold more than a Classic start keeps");
}

static void classicRecordReset(void* registers, void*) {
    if (!classicNow()) return;
    reduceMainSet(loaderHookRegister(registers, LOADER_REGISTER_R14)
                  + (uint64_t)global_classicSites.recordFromR14);
}


static const ULONGLONG prologueWaitMs = 30000;

static volatile LONG64 global_prologueRecord = 0;
static ULONGLONG       global_prologueSince = 0;

static void setBuildStarted(void* registers, void*) {
    if (!classicNow()) return;
    const uint64_t record = loaderHookRegister(registers, LOADER_REGISTER_RCX);
    uint8_t entries[AGAIN_SET_ENTRIES_MOST * AGAIN_SET_ENTRY_BYTES];
    unsigned prologueCount = 0;
    if (setHoldsData(record, AGAIN_PAIRED_SET)
        || !readSet(record, AGAIN_PAIRED_SET, entries, &prologueCount)
        || prologueCount || !setHoldsData(record, mainSet)
        || !setHoldsOnlyKept(record, mainSet))
        return;
    InterlockedExchange64(&global_prologueRecord, (LONG64)record);
    global_prologueSince = GetTickCount64();
}

static void emptyMainSetAfterPrologue(void) {
    const RecordLayout* r = &partTwoRecordLayout;
    const uint64_t record = (uint64_t)global_prologueRecord;
    if (!record) return;
    if (!setHoldsData(record, AGAIN_PAIRED_SET)) {
        if (GetTickCount64() - global_prologueSince > prologueWaitMs)
            InterlockedExchange64(&global_prologueRecord, 0);
        return;
    }
    InterlockedExchange64(&global_prologueRecord, 0);
    const uint64_t set = record + r->setsAt + (uint64_t)mainSet * AGAIN_SET_BYTES;
    uint8_t empty[AGAIN_SET_BYTES];
    memset(empty, 0, sizeof(empty));
    if (!copyToGame(set, empty, AGAIN_SET_BYTES)
        || !writeByte(record + r->setHeldAt + (uint64_t)mainSet, 0)
        || !copyToGame(record + r->meleeWeaponsAt + (uint64_t)mainSet * r->meleeWeaponBytes,
                       empty, r->meleeWeaponBytes))
        writeLog("the main-story set could not be emptied after the "
                 "first prologue's set was built, so the main story starts "
                 "with what that set holds");
}


static uint64_t playerNow(unsigned* id) {
    const ClassicSites* s = &global_classicSites;
    uint64_t record = 0, object = 0;
    unsigned want = 0, idNow = 0;
    *id = 0;
    if (!s->playerHandle
        || !readQword(s->playerHandle, &record) || !record
        || !readDword(s->playerId, &want) || !want
        || !readQword(record + s->playerObject, &object) || !object
        || !readDword(object + s->playerProcessId, &idNow)
        || idNow != want)
        return 0;
    *id = idNow;
    return object;
}

static uint64_t controllerOf(uint64_t player, uint64_t* inventory) {
    uint64_t controller = 0, table = 0, slot = 0;
    *inventory = 0;
    if (!readQword(player + global_classicSites.controllerAt, &controller)
        || !controller || !readQword(controller, &table)
        || !readQword(table + inventorySlot, &slot)
        || !codeMatches(slot, inventoryCode))
        return 0;
    *inventory = controller + inventoryAt;
    return controller;
}


static const char* const treeName[] = {
    "*ellie-upgrade-collection*", "*abby-upgrade-collection*",
    "*ellie-upgrade-collection-grounded*", "*abby-upgrade-collection-grounded*",
};
static const int treeCount = 4;
static const int treeBranchesMost = 8;
static const int treeNodesMost = 8;
static const unsigned branchBytes = 0x48;
static const unsigned branchNodesCountAt = 0x20;
static const unsigned branchManualAt = 0x38;
static const unsigned branchNodesAt = 0x40;
static const unsigned nodeBytes = 0x50;
static const unsigned nodeRequirementAt = 0x28;
static const unsigned nodeAlternativeAt = 0x30;
static const int lookUpEveryTicks = 60;
static const int lookUpTries = 300;

struct UpgradeNode {
    uint64_t upgrade;
    uint64_t requirement;
    uint64_t alternative;
    uint64_t extra;
    int      index;
};

struct UpgradeBranch {
    int         count;
    UpgradeNode node[treeNodesMost];
};

struct UpgradeTree {
    int           known;
    int           count;
    UpgradeBranch branch[treeBranchesMost];
};

typedef const uint64_t* (*ScriptLookupFn)(uint64_t id);
typedef void (*UpgradeChangeFn)(uint64_t controller, uint64_t upgrade);

static UpgradeTree global_trees[treeCount];
static uint64_t    global_upgradeIds = 0;
static uint64_t    global_upgradeRecords = 0;
static int         global_upgradeCount = 0;
static int         global_treeLookups = 0;
static int         global_treeTicks = 0;
static int         global_treesDone = 0;

static int           global_disabledByPlugin[upgradesMost];
static int           global_lockedNow[upgradesMost];
static int           global_taken[upgradesMost];
static unsigned      global_lossTick[upgradesMost];
static unsigned      global_lockPlayer = 0;
static int           global_lockCharacter = -1;
static unsigned      global_lockTicks = 0;
static volatile LONG global_character = -1;
static int           global_locksSaid = 0;

static const int foundMost = 64;
static uint64_t global_found[AGAIN_CHARACTERS][foundMost];
static int      global_foundCount[AGAIN_CHARACTERS];

static uint64_t global_stunBombRecipe = 0;
static uint64_t global_smokeBombRecipe = 0;
static uint64_t global_silencerRecipe = 0;
static uint64_t global_improvedSilencers = 0;

static void forgetFoundRequirements(void) {
    global_foundCount[0] = global_foundCount[1] = 0;
}

static const uint64_t* scriptLookup(uint64_t id) {
    const uint64_t* value = nullptr;
    AGAIN_TRY { value = ((ScriptLookupFn)global_classicSites.scriptLookup)(id); }
    AGAIN_EXCEPT { value = nullptr; }
    return value;
}

static uint64_t scriptValueOf(uint64_t id) {
    const uint64_t* value = scriptLookup(id);
    uint64_t bound = 0;
    return value && readQword((uint64_t)value, &bound) ? bound : 0;
}

static int upgradeIndexOf(uint64_t id) {
    for (int i = 0; i < global_upgradeCount; ++i) {
        uint64_t at = 0;
        if (readQword(global_upgradeIds + 8ull * (uint64_t)i, &at) && at == id)
            return i;
    }
    return -1;
}

static int readTree(uint64_t collection, int abby, UpgradeTree* tree) {
    unsigned branches = 0;
    uint64_t branchAt = 0;
    memset(tree, 0, sizeof(*tree));
    if (!readDword(collection, &branches) || !branches
        || branches > (unsigned)treeBranchesMost
        || !readQword(collection + 8, &branchAt) || !branchAt)
        return 0;
    tree->count = (int)branches;
    for (unsigned b = 0; b < branches; ++b) {
        const uint64_t branch = branchAt + (uint64_t)b * branchBytes;
        unsigned nodes = 0;
        uint64_t nodeAt = 0, manual = 0;
        if (!readDword(branch + branchNodesCountAt, &nodes)
            || nodes > (unsigned)treeNodesMost
            || !readQword(branch + branchNodesAt, &nodeAt)
            || (nodes && !nodeAt))
            return 0;
        if (readQword(branch + branchManualAt, &manual)) keepAtStart(manual);
        tree->branch[b].count = (int)nodes;
        for (unsigned n = 0; n < nodes; ++n) {
            const uint64_t at = nodeAt + (uint64_t)n * nodeBytes;
            UpgradeNode* node = &tree->branch[b].node[n];
            if (!readQword(at, &node->upgrade) || !node->upgrade
                || !readQword(at + nodeRequirementAt, &node->requirement)
                || !readQword(at + nodeAlternativeAt, &node->alternative))
                return 0;
            node->index = upgradeIndexOf(node->upgrade);
            node->extra = abby && node->upgrade == global_improvedSilencers
                        ? global_silencerRecipe : 0;
        }
    }
    tree->known = 1;
    return 1;
}

static void lookUpTrees(void) {
    if (!global_locksFound || global_treesDone) return;
    if (global_treeLookups && ++global_treeTicks < lookUpEveryTicks) return;
    global_treeTicks = 0;
    if (++global_treeLookups > lookUpTries) {
        global_treesDone = 1;
        writeLog("the upgrade trees were not found in the game's data, "
                 "so no upgrade is locked");
        return;
    }
    if (!global_upgradeIds) {
        const uint64_t map = scriptValueOf(global_classicSites.upgradeMapId);
        unsigned count = 0;
        uint64_t ids = 0, records = 0;
        if (!map || !readDword(map, &count) || !count
            || count > (unsigned)upgradesMost || !readQword(map + 8, &ids)
            || ids < AGAIN_SMALLEST_POINTER || !readQword(map + mapValuesAt, &records)
            || records < AGAIN_SMALLEST_POINTER)
            return;
        global_upgradeCount = (int)count;
        global_upgradeRecords = records;
        global_upgradeIds = ids;
    }
    int known = 0;
    for (int t = 0; t < treeCount; ++t) {
        if (global_trees[t].known) {
            ++known;
            continue;
        }
        const uint64_t collection = scriptValueOf(idOfName(treeName[t]));
        if (collection && readTree(collection, t % 2, &global_trees[t])) ++known;
    }
    if (known == treeCount) global_treesDone = 1;
}

struct HeldItems {
    unsigned count;
    uint64_t item[inventoryEntriesMost];
};

static int readHeldItems(uint64_t inventory, HeldItems* held) {
    unsigned count = 0;
    uint64_t entries = 0;
    held->count = 0;
    if (!readDword(inventory, &count) || count > inventoryEntriesMost
        || !readQword(inventory + 8, &entries))
        return 0;
    for (unsigned i = 0; i < count; ++i) {
        const uint64_t at = entries + (uint64_t)i * inventoryEntry;
        uint64_t item = 0;
        unsigned number = 0;
        if (!readQword(at, &item) || !readDword(at + entryHeldAt, &number))
            return 0;
        if (number) held->item[held->count++] = item;
    }
    return 1;
}

static int heldNow(const HeldItems* held, uint64_t item) {
    for (unsigned i = 0; i < held->count; ++i)
        if (held->item[i] == item) return 1;
    return 0;
}

static int requirementFound(uint64_t item, int character,
                            const HeldItems* held) {
    if (!item) return 1;
    for (int k = 0; k < global_foundCount[character]; ++k)
        if (global_found[character][k] == item) return 1;
    if (!heldNow(held, item)
        && !(item == global_stunBombRecipe
             && heldNow(held, global_smokeBombRecipe)))
        return 0;
    if (global_foundCount[character] < foundMost)
        global_found[character][global_foundCount[character]++] = item;
    return 1;
}

static int ownRequirementFound(const UpgradeNode* node, int character,
                               const HeldItems* held) {
    const int either = requirementFound(node->requirement, character, held)
                    || (node->alternative
                        && requirementFound(node->alternative, character,
                                            held));
    return either && requirementFound(node->extra, character, held);
}

static int inCharacterTrees(int character, uint64_t upgrade) {
    for (int t = character; t < treeCount; t += 2) {
        const UpgradeTree* tree = &global_trees[t];
        for (int b = 0; b < tree->count; ++b)
            for (int n = 0; n < tree->branch[b].count; ++n)
                if (tree->branch[b].node[n].upgrade == upgrade) return 1;
    }
    return 0;
}

static int bitOf(const uint64_t* bits, int index) {
    return index >= 0 && (int)(bits[index >> 6] >> (index & 63) & 1ull);
}

static void callUpgradeChange(uint64_t function, uint64_t controller,
                              uint64_t upgrade) {
    AGAIN_TRY { ((UpgradeChangeFn)function)(controller, upgrade); }
    AGAIN_EXCEPT { }
}

struct UpgradeEffect {
    uint64_t recipe;
    uint64_t bonusItem;
    unsigned bonus;
};

static int readUpgradeEffect(int index, UpgradeEffect* effect) {
    memset(effect, 0, sizeof(*effect));
    uint64_t record = 0, type = 0;
    return index >= 0 && index < global_upgradeCount && global_upgradeRecords
        && readQword(global_upgradeRecords + 8ull * (uint64_t)index, &record)
        && record >= AGAIN_SMALLEST_POINTER && readQword(record - 8, &type)
        && type == global_classicSites.upgradeRecordType
        && readQword(record + recordRecipeAt, &effect->recipe)
        && readQword(record + recordBonusItemAt, &effect->bonusItem)
        && readDword(record + recordBonusAt, &effect->bonus);
}

static unsigned bonusOf(uint64_t controller, uint64_t item) {
    unsigned count = 0;
    uint64_t entries = 0;
    if (!item || !readDword(controller + bonusCountAt, &count)
        || count > bonusEntriesMost
        || !readQword(controller + bonusEntriesAt, &entries))
        return 0;
    for (unsigned i = 0; i < count; ++i) {
        const uint64_t at = entries + (uint64_t)i * bonusBytes;
        uint64_t raised = 0;
        unsigned amount = 0;
        if (readQword(at, &raised) && raised == item
            && readDword(at + bonusAmountAt, &amount))
            return amount;
    }
    return 0;
}

static int effectHeld(const UpgradeEffect* effect, uint64_t controller,
                      const HeldItems* held) {
    return (effect->recipe && heldNow(held, effect->recipe))
        || (effect->bonusItem && effect->bonus
            && bonusOf(controller, effect->bonusItem) >= effect->bonus);
}

static void locksFailed(int which, const char* what) {
    if (global_locksSaid & which) return;
    global_locksSaid |= which;
    writeLog("%s, so no upgrade is locked while it is so", what);
}

static void releaseDisabled(void) {
    for (int i = 0; i < upgradesMost; ++i) {
        if (global_disabledByPlugin[i])
            writeByte(global_classicSites.upgradeDisabled + (uint64_t)i, 0);
        global_disabledByPlugin[i] = 0;
        global_lockedNow[i] = 0;
    }
}

static void holdDisabled(void) {
    for (int i = 0; i < upgradesMost; ++i)
        if (global_lockedNow[i]) {
            writeByte(global_classicSites.upgradeDisabled + (uint64_t)i, 1);
            global_disabledByPlugin[i] = 1;
        }
}

static const int lockSettleTicks = 30;
static int global_lockSettle = 0;
static int global_notClassicTicks = 0;

static void keepLocks(void) {
    const ClassicSites* s = &global_classicSites;
    if (!global_locksFound || !global_treesDone) return;
    ++global_lockTicks;
    if (!classicNow()) {
        if (global_notClassicTicks < lockSettleTicks
            && ++global_notClassicTicks == lockSettleTicks)
            releaseDisabled();
        return;
    }
    global_notClassicTicks = 0;
    unsigned id = 0;
    const uint64_t player = playerNow(&id);
    uint64_t inventory = 0;
    const uint64_t controller = player ? controllerOf(player, &inventory) : 0;
    if (!controller) {
        holdDisabled();
        return;
    }
    const int character = (int)global_character;
    const int grounded =
        gameInfoNumber(partTwoSnapshotLayout.difficultyAt, -1) == difficultyGrounded;
    const int tree = character == 0 || character == 1
                   ? character + (grounded ? 2 : 0) : -1;
    if (tree < 0 || !global_trees[tree].known) {
        releaseDisabled();
        return;
    }
    int fresh = 0;
    if (character != global_lockCharacter) {
        releaseDisabled();
        global_lockCharacter = character;
        fresh = 1;
    } else if (id != global_lockPlayer) {
        fresh = 1;
    }
    if (fresh) {
        memset(global_taken, 0, sizeof(global_taken));
        memset(global_lossTick, 0, sizeof(global_lossTick));
        global_lockPlayer = id;
        global_lockSettle = lockSettleTicks;
    }
    const int settling = global_lockSettle > 0;
    if (settling) --global_lockSettle;
    uint64_t table = 0, gain = 0, loss = 0;
    if (!readQword(controller, &table)
        || !readQword(table + upgradeGainSlot, &gain)
        || !readQword(table + upgradeLossSlot, &loss)
        || gain != s->upgradeGain || loss != s->upgradeLoss) {
        locksFailed(2, "the player's inventory controller does not gain and "
                       "lose upgrades through the functions found");
        releaseDisabled();
        return;
    }
    HeldItems held;
    uint64_t bits[upgradeWords];
    if (!readHeldItems(inventory, &held)
        || !readMemory(s->upgradeBits, bits, sizeof(bits))) {
        holdDisabled();
        return;
    }

    const UpgradeTree* used = &global_trees[tree];
    const UpgradeTree* other = &global_trees[tree ^ 1];
    for (int b = 0; b < other->count; ++b)
        for (int n = 0; n < other->branch[b].count; ++n) {
            const UpgradeNode* node = &other->branch[b].node[n];
            if (!bitOf(bits, node->index)
                || inCharacterTrees(character, node->upgrade))
                continue;
            if (settling) {
                holdDisabled();
                return;
            }
            locksFailed(1, "the player owns an upgrade of the other "
                           "character's trees, so the character read is not "
                           "the one played");
            releaseDisabled();
            return;
        }

    int locked[upgradesMost];
    memset(locked, 0, sizeof(locked));
    for (int b = 0; b < used->count; ++b) {
        int before = 0;
        for (int n = 0; n < used->branch[b].count; ++n) {
            const UpgradeNode* node = &used->branch[b].node[n];
            if (node->index < 0 || !bitOf(bits, node->index)) continue;
            if (before || !ownRequirementFound(node, character, &held)) {
                locked[node->index] = 1;
                before = 1;
            }
        }
    }
    for (int b = 0; b < used->count; ++b)
        for (int n = 0; n < used->branch[b].count; ++n) {
            const UpgradeNode* node = &used->branch[b].node[n];
            const int i = node->index;
            if (i < 0) continue;
            UpgradeEffect effect;
            if (locked[i]) {
                writeByte(s->upgradeDisabled + (uint64_t)i, 1);
                global_disabledByPlugin[i] = 1;
                if (!settling
                    && (!global_lossTick[i]
                        || global_lockTicks - global_lossTick[i]
                               >= (unsigned)lockSettleTicks)
                    && readUpgradeEffect(i, &effect)
                    && effectHeld(&effect, controller, &held)) {
                    callUpgradeChange(s->upgradeLoss, controller, node->upgrade);
                    global_taken[i] = 1;
                    global_lossTick[i] = global_lockTicks;
                }
            } else if (!settling && global_taken[i]) {
                global_taken[i] = 0;
                if (bitOf(bits, i) && readUpgradeEffect(i, &effect)
                    && !effectHeld(&effect, controller, &held))
                    callUpgradeChange(s->upgradeGain, controller, node->upgrade);
            }
        }
    for (int i = 0; i < upgradesMost; ++i) {
        if (global_disabledByPlugin[i] && !locked[i]) {
            writeByte(s->upgradeDisabled + (uint64_t)i, 0);
            global_disabledByPlugin[i] = 0;
        }
        global_lockedNow[i] = locked[i];
    }
}

static void setChosen(void* registers, void*) {
    const int character = (int)(uint32_t)loaderHookRegister(registers,
                                                             LOADER_REGISTER_RBX);
    if (character == 0 || character == 1)
        InterlockedExchange(&global_character, character);
}


static const char* const firstPlaythroughScript[] = {
    "ss-pat-library-grow-house-reveal",
    "ss-sea-arrival",
    "ss-sea-hotel-upgrade-selector",
    "ss-joe-school-interrogation-cine-part-two",
    "ss-fob-stadium-exit-gun-range-igc",
};
static const int firstPlaythroughScripts =
    (int)(sizeof(firstPlaythroughScript) / sizeof(firstPlaythroughScript[0]));
static uint64_t global_firstPlaythroughId[firstPlaythroughScripts];

static const char* const classicQuestionName[] = {
    "is-new-game-plus?", "get-new-game-plus-mode", "player-upgrade-purchased?",
};
static const int classicQuestions = 3;
static const int purchasedQuestion = 2;
static volatile LONG64 global_classicQuestionNative[classicQuestions];
static volatile LONG64 global_classicQuestionCode[classicQuestions];
static int             global_questionRefused = 0;
static int             global_questionLookups = 0;
static int             global_questionTicks = 0;
static int             global_questionsDone = 0;

typedef uint64_t (*ScriptContextFn)(void);

static uint64_t runningStateScript(void) {
    if (!global_askerFound) return 0;
    uint64_t context = 0;
    AGAIN_TRY { context = ((ScriptContextFn)global_classicSites.scriptContext)(); }
    AGAIN_EXCEPT { context = 0; }
    unsigned depth = 0;
    uint64_t instance = 0, script = 0;
    return context && readDword(context + contextDepthAt, &depth)
        && depth < contextEntriesMost
        && readQword(context + (uint64_t)depth * contextEntryBytes, &instance)
        && instance >= AGAIN_SMALLEST_POINTER
        && readQword(instance + global_classicSites.instanceScriptAt, &script)
        ? script : 0;
}

static int classicAnswers(int question, int count, const uint64_t* arguments) {
    if (question == purchasedQuestion) {
        uint64_t upgrade = 0;
        const int i = count >= 1
                   && readQword((uint64_t)(uintptr_t)arguments, &upgrade)
                   ? upgradeIndexOf(upgrade) : -1;
        return i >= 0 && global_lockedNow[i];
    }
    const uint64_t script = runningStateScript();
    for (int s = 0; s < firstPlaythroughScripts && script; ++s)
        if (global_firstPlaythroughId[s] == script) return 1;
    return 0;
}

static uint64_t* askClassicQuestion(int question, uint64_t* answer, int count,
                                    const uint64_t* arguments, uint64_t native) {
    uint64_t* given = ((PlainNativeFunction)(uintptr_t)global_classicQuestionCode[question])(
        answer, count, arguments, native);
    if (given && classicNow() && classicAnswers(question, count, arguments))
        writeQword((uint64_t)(uintptr_t)given, 0);
    return given;
}

static uint64_t* askNewGamePlus(uint64_t* answer, int count,
                                const uint64_t* arguments, uint64_t native) {
    return askClassicQuestion(0, answer, count, arguments, native);
}

static uint64_t* askNewGamePlusMode(uint64_t* answer, int count,
                                    const uint64_t* arguments,
                                    uint64_t native) {
    return askClassicQuestion(1, answer, count, arguments, native);
}

static uint64_t* askUpgradePurchased(uint64_t* answer, int count,
                                     const uint64_t* arguments,
                                     uint64_t native) {
    return askClassicQuestion(purchasedQuestion, answer, count, arguments, native);
}

static const PlainNativeFunction classicQuestionAnswerer[] = {
    askNewGamePlus, askNewGamePlusMode, askUpgradePurchased,
};

static int replaceClassicQuestion(int question, uint64_t native) {
    return swapNative(native, 0, (uint64_t)(uintptr_t)classicQuestionAnswerer[question],
                      &global_classicQuestionCode[question]);
}

static void lookUpQuestions(void) {
    if (!global_scriptsFound || global_questionsDone) return;
    if (global_questionLookups && ++global_questionTicks < lookUpEveryTicks)
        return;
    global_questionTicks = 0;
    int done = 0;
    for (int q = 0; q < classicQuestions; ++q) {
        if (!global_classicQuestionNative[q])
            InterlockedExchange64(&global_classicQuestionNative[q],
                                  (LONG64)scriptValueOf(idOfName(
                                      classicQuestionName[q])));
        const uint64_t native = (uint64_t)global_classicQuestionNative[q];
        if (native && !global_classicQuestionCode[q]
            && !(global_questionRefused & (1 << q))
            && !replaceClassicQuestion(q, native)) {
            global_questionRefused |= 1 << q;
            writeLog("the game's %s is not a script native as "
                     "expected, so %s", classicQuestionName[q],
                     q == purchasedQuestion
                         ? "the skill tree shows a locked upgrade as bought"
                         : "every story script sees New Game Plus");
        }
        if (global_classicQuestionCode[q] || (global_questionRefused & (1 << q)))
            ++done;
    }
    if (done == classicQuestions) {
        global_questionsDone = 1;
        return;
    }
    if (++global_questionLookups <= lookUpTries) return;
    global_questionsDone = 1;
    for (int q = 0; q < classicQuestions; ++q)
        if (!global_classicQuestionNative[q])
            writeLog("the game's %s was not found among the script "
                     "natives, so %s", classicQuestionName[q],
                     q == purchasedQuestion
                         ? "the skill tree shows a locked upgrade as bought"
                         : "every story script sees New Game Plus");
}


static volatile LONG global_ticking = 0;

static void classicTick(void) {
    if (!global_classicOffered) return;
    if (InterlockedCompareExchange(&global_ticking, 1, 0) != 0) return;
    readLoadedTag();
    if (InterlockedExchange(&global_foundForgetDue, 0)) forgetFoundRequirements();
    emptyMainSetAfterPrologue();
    lookUpTrees();
    lookUpQuestions();
    keepLocks();
    InterlockedExchange(&global_ticking, 0);
}


static void findCommonParts(const ParsedPattern* found) {
    ClassicSites* s = &global_classicSites;
    const uint64_t player = onlyPlace(&found[classicPlayer]);
    if (player) {
        unsigned char object = 0;
        s->playerHandle = ripTarget(player + playerHandleAt, 0, 4);
        s->playerId = ripTarget(player + playerIdAt, 0, 4);
        if (readGameBytes(player + playerObjectAt, &object, sizeof(object)))
            s->playerObject = object;
        readGameBytes(player + playerProcessIdAt, &s->playerProcessId,
                      sizeof(s->playerProcessId));
        if (s->playerId != s->playerHandle + 8 || !s->playerObject
            || !s->playerProcessId || s->playerProcessId > 0xFFFF)
            s->playerHandle = 0;
    }
    const uint64_t give = onlyPlace(&found[classicGive]);
    unsigned controllerAt = 0;
    if (give && readGameBytes(give + giveControllerAt, &controllerAt, sizeof(controllerAt))
        && controllerAt && controllerAt < 0x10000)
        s->controllerAt = controllerAt;

    s->scriptLookup = loaderFindFunction("ScriptManager::Lookup", scriptLookupSignature);
}

static void findClassicStart(const ParsedPattern* found, uint64_t stepFunction,
                             char* missed, size_t room) {
    ClassicSites* s = &global_classicSites;
    const unsigned modeAt = partTwoNewGamePlusLayout.rootMode;
    const unsigned chapterAt = partTwoNewGamePlusLayout.rootChapter;
    const uint64_t start = onlyPlace(&found[classicStartChoice]);
    const uint64_t test = onlyPlace(&found[classicChapterTest]);
    const uint64_t step = start ? functionStartBefore(start) : 0;
    if (!step || (stepFunction && step != stepFunction) || !test
        || functionStartBefore(test) != step
        || !codeDwordIs(start + startModeFieldAt, modeAt)
        || !codeDwordIs(start + startModeStoreAt, modeAt)
        || !codeDwordIs(test + chapterTestModeAt, modeAt)
        || !codeDwordIs(test + chapterTestChapterAt, chapterAt)) {
        addToList(missed, room, "RootGame's New Game Plus mode field and chapter chosen");
    } else {
        s->rowChoice = ripTarget(start + startChoiceReadAt, 0, 4);
        if (!inData(s->rowChoice))
            addToList(missed, room, "the New Game+ Mode row's choice");
    }
    const uint64_t commit = onlyPlace(&found[classicCommit]);
    const uint64_t speedRun = onlyPlace(&found[classicSpeedRun]);
    const uint64_t others = onlyPlace(&found[classicOtherPaths]);
    unsigned char skip = 0;
    if (!commit || !speedRun || !others
        || ripTarget(commit + commitPathsAt, 0, 4) != speedRun
        || !readGameBytes(speedRun + speedRunSkipAt, &skip, sizeof(skip))
        || speedRun + speedRunSkipAt + 1 + (uint64_t)(int64_t)(int8_t)skip
               != others
        || !codeDwordIs(commit + commitKindAt, partTwoSaveLayout.rootKind)
        || !codeDwordIs(speedRun + speedRunChapterAt, chapterAt)
        || !codeDwordIs(speedRun + speedRunModeAt, modeAt)
        || !codeDwordIs(others + otherChapterTestAt, chapterAt)
        || !codeDwordIs(others + otherChapterAt, chapterAt)
        || !codeDwordIs(others + otherModeAt, modeAt))
        addToList(missed, room, "Menu2::RootGame::Saving::Enter's start of a new game");
    s->stepFunction = step;
    s->start = start ? start + startSiteAt : 0;
    s->commit = commit;
}

static uint64_t placeNaming(const ParsedPattern* pattern, int displacementAt,
                            uint64_t target, int offset) {
    const uint64_t place = onlyPlace(pattern);
    return place && target
        && ripTarget(place + displacementAt, 0, 4) == target
        ? place + (uint64_t)(int64_t)offset : 0;
}

static void findClassicRow(const ParsedPattern* found, char* missed, size_t room) {
    ClassicSites* s = &global_classicSites;
    const uint64_t block = onlyPlace(&found[classicOptionTexts]);
    if (!block
        || !readGameBytes(block + optionTextSecondAt, &s->fullLoadoutText,
                          sizeof(s->fullLoadoutText))
        || !s->fullLoadoutText)
        addToList(missed, room, "the New Game+ Mode row's option texts");
    else
        s->optionTexts = block;

    const uint64_t choice = s->rowChoice;
    s->rangeJump = placeNaming(&found[classicRange], rangeChoiceReadAt, choice, rangeJumpAt);
    s->positionJump = placeNaming(&found[classicPosition], positionChoiceReadAt, choice,
                                  positionJumpAt);
    s->moveJump = placeNaming(&found[classicMove], moveChoiceStoreAt, choice, moveJumpAt);
    s->moderateSite = placeNaming(&found[classicModerate], moderateChoiceStoreAt, choice,
                                  moderateSiteAt);
    if (s->moderateSite
        && ripTarget(s->moderateSite - moderateSiteAt + moderateStepCallAt, 0, 4)
               != s->stepFunction)
        s->moderateSite = 0;
    if (!s->rangeJump) addToList(missed, room, "the New Game+ Mode row's number of choices");
    if (!s->positionJump)
        addToList(missed, room, "the New Game+ Mode row's reading of its choice");
    if (!s->moveJump) addToList(missed, room, "the New Game+ Mode row's storing of its choice");
    if (!s->moderateSite)
        addToList(missed, room, "the Moderate button's storing of the New Game+ Mode "
                                "row's choice");

    const uint64_t pushed = onlyPlace(&found[classicAccessPush]);
    const uint64_t flow = pushed ? functionStartBefore(pushed) : 0;
    char page[64];
    if (!flow || !codeMatches(flow, flowOpening)
        || !readText(ripTarget(pushed + accessPageNameAt, 0, 4), page, sizeof(page))
        || strcmp(page, newGamePageName) != 0)
        addToList(missed, room, "PushPageForNewGameFlow's push of the New Game Plus start "
                                "page");
    else
        s->accessPush = pushed + accessPushSiteAt;

    const uint64_t update = onlyPlace(&found[classicComponentUpdate]);
    s->componentSource = update ? update + componentSourceAt : 0;
    if (!s->componentSource)
        addToList(missed, room, "the Component update's test of a changed data source");
}

static int findWorkerFolder(const ParsedPattern* found) {
    const uint64_t read = onlyPlace(&found[classicWorkerSlotRead]);
    return read
        && ripTarget(read + workerSlotSkipAt, 0, 4)
               == global_classicSites.loaded + loadedSkippedTo
        && codeMatches(ripTarget(read + workerSlotCallAt, 0, 4), workerSlotCode);
}

static int installClassicOffer(const ParsedPattern* found, uint64_t stepFunction,
                               const CallSearch* readerCalls) {
    ClassicSites* s = &global_classicSites;
    const RecordLayout* r = &partTwoRecordLayout;
    char missed[1024];
    missed[0] = 0;
    if (!global_gameInfoAt) addToList(missed, sizeof(missed), "GameInfo, which holds the game's mode");
    findClassicStart(found, stepFunction, missed, sizeof(missed));

    const uint64_t first = onlyPlace(&found[classicHeaderFirst]);
    const uint64_t second = onlyPlace(&found[classicHeaderSecond]);
    s->headerFirst = first ? first + headerFirstTestAt : 0;
    s->headerSecond = second ? second + headerSecondTestAt : 0;
    if (!s->headerFirst || !s->headerSecond)
        addToList(missed, sizeof(missed), "the save header writer's tests of the Full Loadout mode");

    const uint64_t loaded = onlyPlace(&found[classicLoaded]);
    s->loaded = loaded ? loaded + loadedSiteAt : 0;
    if (!codeMatches(s->loaded, loadedSiteCode))
        addToList(missed, sizeof(missed), "the place in Saver::Update where a load is logged as "
                                          "succeeded");
    else if (!findWorkerFolder(found))
        addToList(missed, sizeof(missed), "the place the save worker's load takes its folder from");
    if (!global_savedataTextAt) addToList(missed, sizeof(missed), "the savedata folder");

    const uint64_t loop = onlyPlace(&found[classicResetLoop]);
    unsigned holds = 0, set0 = 0, melee = 0;
    if (!loop || !codeMatches(loop + resetHoldsLeaAt, "49 8D B6 ?? ?? ?? ??")
        || !codeMatches(loop + resetSetLeaAt, "49 8D 8E ?? ?? ?? ??")
        || !codeMatches(loop + resetMeleeLeaAt, "49 8D 8E ?? ?? ?? ??")
        || !codeMatches(loop + resetDoneAt, "49 81 C6 ?? ?? ?? ??")
        || !readGameBytes(loop + resetHoldsLeaAt + 3, &holds, sizeof(holds))
        || !readGameBytes(loop + resetSetLeaAt + 3, &set0, sizeof(set0))
        || !readGameBytes(loop + resetMeleeLeaAt + 3, &melee, sizeof(melee))
        || (int64_t)(int32_t)holds - (int64_t)(int32_t)set0
               != (int64_t)r->setHeldAt - (int64_t)r->setsAt
        || (int64_t)(int32_t)melee - (int64_t)(int32_t)set0
               != (int64_t)r->meleeWeaponsAt - (int64_t)r->setsAt) {
        addToList(missed, sizeof(missed), "the New Game Plus reset of the player records");
    } else {
        s->resetDone = loop + resetDoneAt;
        s->recordFromR14 = (int64_t)(int32_t)set0 - (int64_t)r->setsAt;
    }

    s->setBuild = onlyPlace(&found[classicSetBuild]);
    if (!s->setBuild) addToList(missed, sizeof(missed), "the inventory set builder");

    findClassicRow(found, missed, sizeof(missed));

    const uint64_t site = readerCalls->count == 1 ? readerCalls->call[0] : 0;
    s->reader = site ? functionStartBefore(site) : 0;
    if (!s->parseData) addToList(missed, sizeof(missed), "jdom::ParseData");
    if (!s->reader) addToList(missed, sizeof(missed), "the widget file reader");

    if (missed[0]) {
        writeLog("%s, since %s were not found as expected", noClassic, missed);
        return 0;
    }

    const uint64_t missingId = idOfName("MENU_NGP_MODE_CLASSIC");
    if (!loaderPatch((void*)(uintptr_t)(s->optionTexts + optionTextFirstAt),
                     &global_offTextId, sizeof(global_offTextId), &missingId)
        || !loaderPatch((void*)(uintptr_t)(s->optionTexts + optionTextSecondAt),
                        &global_classicTextId, sizeof(global_classicTextId),
                        &s->fullLoadoutText)) {
        writeLog("%s, since the loader refused to write the New Game+ Mode row's option "
                 "texts", noClassic);
        return 0;
    }
    const HookPlace hooks[] = {
        { "IWouldDoItAllOverAgain_ClassicStartPressed", s->start, startPressed, nullptr },
        { "IWouldDoItAllOverAgain_ClassicStartMade", s->commit, startMade, nullptr },
        { "IWouldDoItAllOverAgain_ClassicHeaderFirst", s->headerFirst, headerWritten,
          (void*)(intptr_t)LOADER_REGISTER_RAX },
        { "IWouldDoItAllOverAgain_ClassicHeaderSecond", s->headerSecond, headerWritten,
          (void*)(intptr_t)LOADER_REGISTER_R8 },
        { "IWouldDoItAllOverAgain_ClassicSaveLoaded", s->loaded, saveLoaded, nullptr },
        { "IWouldDoItAllOverAgain_ClassicRecordReset", s->resetDone, classicRecordReset,
          nullptr },
        { "IWouldDoItAllOverAgain_ClassicSetBuild", s->setBuild, setBuildStarted, nullptr },
        { "IWouldDoItAllOverAgain_ClassicRowTexts", s->optionTexts + optionTextsJumpAt,
          optionTextsWritten, nullptr },
        { "IWouldDoItAllOverAgain_ClassicRowRange", s->rangeJump, rowRangeAnswered, nullptr },
        { "IWouldDoItAllOverAgain_ClassicRowPosition", s->positionJump, rowPositionAnswered,
          nullptr },
        { "IWouldDoItAllOverAgain_ClassicRowMove", s->moveJump, rowMoved, nullptr },
        { "IWouldDoItAllOverAgain_ClassicRowModerate", s->moderateSite, moderateStored,
          nullptr },
        { "IWouldDoItAllOverAgain_ClassicRowOpening", s->accessPush, accessPagePushed,
          nullptr },
        { "IWouldDoItAllOverAgain_RowRefill", s->componentSource, componentSourceRead,
          nullptr },
    };
    if (!placeHooks(hooks, (int)_countof(hooks), noClassic))
        return 0;
    if (!loaderHookFunction("SaveManager::Start", partTwoStartSignature, loadStarting,
                            nullptr)) {
        writeLog("%s, since the loader refused the hook on SaveManager::Start", noClassic);
        return 0;
    }
    if (!loaderHookFunction("ScriptManager::ListenerUpdate", listenerUpdateSignature,
                            gameTick, nullptr)) {
        writeLog("%s, since the loader refused the hook on ScriptManager::ListenerUpdate, "
                 "the tick a save's tag is read on", noClassic);
        return 0;
    }
    const HookPlace reader[] = {
        { "IWouldDoItAllOverAgain_WidgetFileRead", s->reader, widgetFileRead, nullptr },
    };
    return placeHooks(reader, 1, noClassic);
}

static const char* const noLocks =
    "no upgrade is locked in a Classic playthrough";

static int installLocks(const ParsedPattern* found) {
    ClassicSites* s = &global_classicSites;
    char missed[512];
    missed[0] = 0;
    if (!s->playerHandle || !s->controllerAt)
        addToList(missed, sizeof(missed), "the player or its inventory controller");
    if (!s->scriptLookup) addToList(missed, sizeof(missed), "ScriptManager::Lookup");
    const uint64_t test = onlyPlace(&found[classicUpgradeTest]);
    if (!test) {
        addToList(missed, sizeof(missed), "the game's test of an upgrade");
    } else {
        s->upgradeDisabled = ripTarget(test + upgradeDisabledAt, 0, 4);
        s->upgradeBits = ripTarget(test + upgradeBitsAt, 0, 4);
        readGameBytes(test + upgradeMapIdAt, &s->upgradeMapId, sizeof(s->upgradeMapId));
        if (!inData(s->upgradeDisabled) || !inData(s->upgradeBits) || !s->upgradeMapId)
            addToList(missed, sizeof(missed), "the upgrades owned");
    }
    s->upgradeGain = onlyPlace(&found[classicUpgradeGain]);
    s->upgradeLoss = onlyPlace(&found[classicUpgradeLoss]);
    const uint64_t gain = s->upgradeGain;
    const uint64_t loss = s->upgradeLoss;
    if (!gain || !loss || !codeMatches(loss + lossBonusAt, lossBonusCode)
        || !codeMatches(loss + lossAmountAt, lossAmountCode))
        addToList(missed, sizeof(missed), "the inventory controller's gain and loss of an "
                                          "upgrade");
    const uint64_t lookup = gain && codeMatches(gain + gainRecordCallAt, gainRecordCall)
        ? ripTarget(gain + gainRecordCallAt + gainRecordTargetAt, 0, 4) : 0;
    if (!codeMatches(lookup, recordLookupCode)
        || !readGameBytes(lookup + recordTypeAt, &s->upgradeRecordType,
                          sizeof(s->upgradeRecordType))
        || !s->upgradeRecordType)
        addToList(missed, sizeof(missed), "the game's lookup of an upgrade's record");
    const uint64_t chosen = onlyPlace(&found[classicSetChosen]);
    if (!chosen)
        addToList(missed, sizeof(missed), "the choice of the character's inventory set");
    if (missed[0]) {
        writeLog("%s, since %s were not found as expected", noLocks, missed);
        return 0;
    }
    const HookPlace hooks[] = {
        { "IWouldDoItAllOverAgain_ClassicSetChosen", chosen + setChosenSiteAt, setChosen,
          nullptr },
    };
    return placeHooks(hooks, 1, noLocks);
}

static const char* const noScripts =
    "every story script sees New Game Plus in a Classic playthrough, and the "
    "skill tree shows a locked upgrade as bought";

static int installScripts(const ParsedPattern* found) {
    ClassicSites* s = &global_classicSites;
    char missed[256];
    missed[0] = 0;
    if (!s->scriptLookup) addToList(missed, sizeof(missed), "ScriptManager::Lookup");
    if (!onlyPlace(&found[classicPlainCall]))
        addToList(missed, sizeof(missed), "the script machines' call of a native");
    if (missed[0]) {
        writeLog("%s, since %s were not found as expected", noScripts, missed);
        return 0;
    }

    s->scriptContext = onlyPlace(&found[classicScriptContext]);
    const uint64_t instanceEnd = onlyPlace(&found[classicContextInstance]);
    const uint64_t instanceGetter = instanceEnd ? functionStartBefore(instanceEnd) : 0;
    const uint64_t instanceOf = onlyPlace(&found[classicInstanceOf]);
    const uint64_t compare = onlyPlace(&found[classicInstanceScript]);
    unsigned char scriptAt = 0;
    if (!s->scriptContext
        || !codeMatches(instanceGetter, contextInstanceOpening)
        || !instanceOf || !compare
        || ripTarget(compare + instanceCallAt, 0, 4) != instanceOf
        || !readGameBytes(compare + instanceScriptByteAt, &scriptAt, sizeof(scriptAt))
        || !scriptAt) {
        writeLog("every story script sees New Game Plus in a Classic playthrough, since "
                 "the game's record of the state script running was not found as expected");
        return 1;
    }
    s->instanceScriptAt = scriptAt;
    global_askerFound = 1;
    return 1;
}

static void installConfirmBoxes(const ParsedPattern* found) {
    static const char* const what =
        "the New Game Plus tests of the boxes shown after START";
    static const char* const consequence =
        "those boxes say NEW GAME+ or NEW GAME by the game's own test, not by "
        "the New Game+ Mode row's choice";
    const uint64_t flow = functionStartBefore(global_classicSites.accessPush);
    const uint64_t confirm = onlyPlace(&found[classicConfirmBox]);
    const uint64_t title = onlyPlace(&found[classicGroundedTitle]);
    const uint64_t body = onlyPlace(&found[classicGroundedBody]);
    const unsigned mode = partTwoNewGamePlusLayout.rootMode;
    if (!flow || !confirm || !title || !body
        || functionStartBefore(confirm) != flow
        || functionStartBefore(title) != flow
        || functionStartBefore(body) != flow
        || !codeDwordIs(confirm + confirmBoxModeAt, mode)
        || !codeDwordIs(title + groundedTitleModeAt, mode)
        || !codeDwordIs(body + groundedBodyModeAt, mode)
        || (global_modeAt
            && ripTarget(confirm + confirmBoxAreaAt, 0, 4) != global_modeAt)) {
        writeLog("%s, since %s were not found as expected", consequence, what);
        return;
    }
    const HookPlace hooks[] = {
        { "IWouldDoItAllOverAgain_ClassicBoxConfirm", confirm + confirmBoxSiteAt,
          confirmBoxFlagged, nullptr },
        { "IWouldDoItAllOverAgain_ClassicBoxGroundedTitle", title + groundedTitleSiteAt,
          groundedTitleFlagged, nullptr },
        { "IWouldDoItAllOverAgain_ClassicBoxGroundedBody", body + groundedBodySiteAt,
          groundedBodyChosen, nullptr },
    };
    placeHooks(hooks, (int)_countof(hooks), consequence);
}

static void installDescription(const ParsedPattern* found) {
    static const char* const consequence =
        "the New Game+ box shows the game's own text";
    const uint64_t flow = functionStartBefore(global_classicSites.accessPush);
    const uint64_t place = onlyPlace(&found[classicDescription]);
    if (!flow || !place || functionStartBefore(place) != flow) {
        writeLog("%s, since the New Game+ box's choice of its text was not found as "
                 "expected", consequence);
        return;
    }
    const HookPlace hooks[] = {
        { "IWouldDoItAllOverAgain_ClassicBoxDescription", place + descriptionSiteAt,
          descriptionChosen, nullptr },
    };
    placeHooks(hooks, 1, consequence);
}

static void findCollectibleRecords(const ParsedPattern* found, uint64_t lookup,
                                   RecordDropSites* d, char* missed, size_t room) {
    const unsigned checkpointBytes = d->copyBytes;
    const uint64_t empty = onlyPlace(&found[classicCollectiblesEmpty]);
    unsigned char recordsTest = 0;
    int ok = empty && functionStartBefore(empty) == lookup
          && readGameBytes(empty + emptyRecordsTestAt, &recordsTest, sizeof(recordsTest))
          && (int)recordsTest == AGAIN_SNAPSHOT_COPIES_WRITTEN;
    for (size_t k = 0; ok && k < sizeof(emptyCheckpointsAt)
                                 / sizeof(emptyCheckpointsAt[0]); ++k)
        ok = ripTarget(empty + emptyCheckpointsAt[k], 0, 4) == global_checkpointAt;
    unsigned bits[collectibleBitsSets] = {}, rest = 0;
    unsigned counts[collectibleLists] = {};
    for (int b = 0; ok && b < collectibleBitsSets; ++b)
        ok = readGameBytes(empty + emptyBitsAt[b], &bits[b], sizeof(bits[b]))
          && readGameBytes(empty + emptyBitsRestAt[b], &rest, sizeof(rest))
          && bits[b] && rest == bits[b] + collectibleBitsWideBytes
          && bits[b] + collectibleBitsBytes <= checkpointBytes;
    for (int l = 0; ok && l < collectibleLists; ++l)
        ok = readGameBytes(empty + emptyListCountAt[l], &counts[l], sizeof(counts[l]))
          && counts[l] + sizeof(unsigned) <= checkpointBytes;
    if (!ok) {
        addToList(missed, room, "the chapter record lookup's emptying of the collectibles "
                                "found");
        return;
    }
    for (int l = 0; l < collectibleLists; ++l) d->listCountAt[l] = counts[l];
    for (int b = 0; b < collectibleBitsSets; ++b) {
        d->bitsAt[b] = bits[b];
        d->bitsBytes[b] = collectibleBitsBytes;
    }
    d->bitSets = collectibleBitsSets;
}

static void installOffRecords(const ParsedPattern* found, uint64_t restore) {
    RecordDropSites d = {};
    char missed[256];
    missed[0] = 0;
    d.copyBytes = partTwoSnapshotLayout.partBytes[AGAIN_SNAPSHOT_GAMEPLAY];
    d.recordBytes = partTwoSnapshotLayout.recordBytes;
    d.recordLayout = &partTwoRecordLayout;
    const uint64_t lookup = restore ? callTarget(restore + AGAIN_PART_TWO_TAKE_CALL) : 0;
    const uint64_t copy = onlyPlace(&found[classicRecordsCopy]);
    if (!lookup || !copy || !inData(global_checkpointAt)
        || !codeMatches(lookup + storeReadAt, storeReadCode)
        || ripTarget(lookup + storeReadAt + 3, 0, 4) != recordStoreAt()
        || functionStartBefore(copy) != lookup
        || !codeDwordIs(lookup + storeReadAt + storeCountAt,
                        partTwoNewGamePlusLayout.recordCount)
        || !codeDwordIs(copy + recordsCopyRecordAt, d.recordBytes)
        || !codeDwordIs(copy + recordsCopyCheckpointAt, d.copyBytes)
        || ripTarget(copy + recordsCopyCheckpointsAt, 0, 4) != global_checkpointAt) {
        addToList(missed, sizeof(missed), "the Chapter Select save's lookup of the chapter's "
                                          "records");
    } else {
        d.start = restore + AGAIN_PART_TWO_TAKE_SITE;
        d.done = restore + AGAIN_PART_TWO_RESTORE_SITE;
        findCollectibleRecords(found, lookup, &d, missed, sizeof(missed));
    }
    installRecordDrop(&d, missed);
}

static const char* const noSaveList =
    "the save list shows New Game+ (...) for every New Game Plus save, as "
    "without the plugin";

static void installSaveCard(const ParsedPattern* found, uint64_t picked) {
    static const char* const noCard =
        "a Classic save's card shows New Game+ (...), as without the plugin";
    ClassicSites* s = &global_classicSites;
    unsigned char jump = 0;
    const uint64_t made = readGameBytes(picked + saveListJumpAt, &jump, sizeof(jump))
                        ? picked + saveListJumpAt + 1 + (uint64_t)(int64_t)(int8_t)jump
                        : 0;
    if (!codeMatches(made, timeLineCallCode)) {
        writeLog("%s, since the save list's play-time line maker was not found as expected",
                 noCard);
        return;
    }
    s->timeLine = ripTarget(made + timeLineCallAt, 0, 4);
    const uint64_t site = onlyPlace(&found[classicCardTime]);
    const uint64_t header = onlyPlace(&found[classicCardHeader]);
    unsigned char flagsPlace = 0, headerPlace = 0, again = 0;
    if (!inCode(s->timeLine) || !site || !header
        || functionStartBefore(site) != functionStartBefore(header)
        || !functionStartBefore(site)
        || !readGameBytes(site + cardFlagsAt, &flagsPlace, sizeof(flagsPlace))
        || !readGameBytes(header + cardHeaderAt, &headerPlace, sizeof(headerPlace))
        || !readGameBytes(header + cardHeaderAgainAt, &again, sizeof(again))
        || again != headerPlace
        || flagsPlace != headerPlace + headerFlagsAt) {
        writeLog("%s, since the save card's play-time line was not found as expected",
                 noCard);
        return;
    }
    s->cardHeader = headerPlace;
    const HookPlace hooks[] = {
        { "IWouldDoItAllOverAgain_ClassicSaveCardTime", site + cardTimeSiteAt, cardTimeChosen,
          nullptr },
    };
    placeHooks(hooks, 1, noCard);
}

static int installTextAnswered(const ParsedPattern* found) {
    static const char* const consequence =
        "the save list shows New Game+ (...) for every New Game Plus save, "
        "the New Game+ box shows the game's own text, as without the plugin, "
        "and the New Game+ Mode row shows no description";
    const uint64_t at = onlyPlace(&found[classicTextAnswered]);
    const uint64_t answered = at ? at + textAnsweredAt : 0;
    if (!codeMatches(answered, textAnsweredCode)) {
        writeLog("%s, since the end of the game's text lookup was not found as expected",
                 consequence);
        return 0;
    }
    const HookPlace hooks[] = {
        { "IWouldDoItAllOverAgain_ClassicTextAnswered", answered, textAnswered, nullptr },
    };
    return placeHooks(hooks, 1, consequence);
}

static void installSaveList(const ParsedPattern* found) {
    const uint64_t list = onlyPlace(&found[classicSaveList]);
    const uint64_t picked = list ? list + saveListTextAt : 0;
    if (!codeMatches(picked, saveListTextCode)) {
        writeLog("%s, since the save list's choice of a save's play-time text was not found "
                 "as expected", noSaveList);
        return;
    }
    const HookPlace hooks[] = {
        { "IWouldDoItAllOverAgain_ClassicSaveListText", picked, saveListTextPicked, nullptr },
    };
    if (!placeHooks(hooks, 1, noSaveList)) return;
    installSaveCard(found, picked);
}

static void nameRowParts(void) {
    for (int k = 0; k < pageKeyCount; ++k)
        global_pageKeyId[k] = idOfName(pageKeyName[k]);
    global_rowSettingId = idOfName(modeSettingName);
    global_offTextId = idOfName("MENU_OFF");
    global_sourceKeyId = idOfName("source");
}

static const char* const noSelectRow =
    "chapter, encounter and cinematic select starts show the New Game+ Mode row only where "
    "the save held is New Game Plus";

static void installSelectRow(const ParsedPattern* found) {
    if (!global_newGamePlusPlaced) {
        writeLog("%s, since New Game Plus from the last completed save is not offered",
                 noSelectRow);
        return;
    }
    const uint64_t at = onlyPlace(&found[classicRowHidden]);
    const uint64_t site = at ? at + rowHiddenSiteAt : 0;
    if (!siteUsable(site, partTwoRowHiddenSiteCode, 10)) {
        writeLog("%s, since the New Game+ Mode row's test of whether it is hidden was not "
                 "found as expected", noSelectRow);
        return;
    }
    const HookPlace hooks[] = {
        { "IWouldDoItAllOverAgain_RowHidden", site, rowHiddenAsked, nullptr },
    };
    if (placeHooks(hooks, 1, noSelectRow)) InterlockedExchange(&global_rowOverridden, 1);
}

static const char* const noPartOneRow =
    "chapter, encounter and cinematic select starts show no New Game+ Mode row, and each is "
    "New Game Plus only where the save held is";

static void installPartOneRow(const ParsedPattern* hidden, const ParsedPattern* push,
                              const ParsedPattern* texts, const ParsedPattern* range,
                              const ParsedPattern* update, const ParsedPattern* box,
                              const CallSearch* readerCalls) {
    ClassicSites* s = &global_classicSites;
    if (!global_newGamePlusPlaced) {
        writeLog("%s, since New Game Plus from the last completed save is not offered",
                 noPartOneRow);
        return;
    }
    char missed[512];
    missed[0] = 0;
    const uint64_t hiddenAt = onlyPlace(hidden);
    const uint64_t hiddenSite = hiddenAt ? hiddenAt + rowHiddenSiteAt : 0;
    if (!siteUsable(hiddenSite, partOneRowHiddenSiteCode, 13))
        addToList(missed, sizeof(missed), "the New Game+ Mode row's test of whether it is "
                                          "hidden");
    const uint64_t pushAt = onlyPlace(push);
    const uint64_t pushed = pushAt ? callTarget(pushAt + partOnePagePushCallAt) : 0;
    if (!siteUsable(pushed, pagePushEntryCode, 5))
        addToList(missed, sizeof(missed), "PushPageForNewGameFlow");
    const uint64_t textsAt = onlyPlace(texts);
    const uint64_t textsSite = textsAt ? textsAt + partOneRowTextsSiteAt : 0;
    if (!siteUsable(textsSite, partOneRowTextsSiteCode, 7))
        addToList(missed, sizeof(missed), "the New Game+ Mode row's option texts");
    const uint64_t rangeAt = onlyPlace(range);
    const uint64_t rangeSite = rangeAt ? rangeAt + partOneRowRangeSiteAt : 0;
    s->rowChoice = rangeAt ? ripTarget(rangeAt + partOneRowRangeValueAt, 0, 4) : 0;
    if (!inData(s->rowChoice) || !siteUsable(rangeSite, jumpSiteCode, AGAIN_JUMP_BYTES))
        addToList(missed, sizeof(missed), "the New Game+ Mode row's number of choices");
    const uint64_t updateAt = onlyPlace(update);
    s->componentSource = updateAt ? updateAt + componentSourceAt : 0;
    if (!s->componentSource)
        addToList(missed, sizeof(missed), "the Component update's test of a changed data "
                                          "source");
    const uint64_t boxAt = onlyPlace(box);
    const uint64_t boxSite = boxAt ? boxAt + partOneBoxFlagSiteAt : 0;
    if (!inData(global_modeAt) || !siteUsable(boxSite, partOneBoxFlagSiteCode, 6)
        || ripTarget(boxAt + partOneBoxFlagAreaAt, 0, 4) != global_modeAt)
        addToList(missed, sizeof(missed), "the New Game Plus test of the box shown after START");
    const uint64_t call = readerCalls->count == 1 ? readerCalls->call[0] : 0;
    s->reader = call ? functionStartBefore(call) : 0;
    if (!s->parseData) addToList(missed, sizeof(missed), "jdom::ParseData");
    if (!s->reader) addToList(missed, sizeof(missed), "the widget file reader");
    if (missed[0]) {
        writeLog("%s, since %s were not found as expected", noPartOneRow, missed);
        return;
    }
    nameRowParts();
    const HookPlace hooks[] = {
        { "IWouldDoItAllOverAgain_RowPagePushed", pushed, rowPagePushed, nullptr },
        { "IWouldDoItAllOverAgain_RowHidden", hiddenSite, rowHiddenAsked, nullptr },
        { "IWouldDoItAllOverAgain_RowTexts", textsSite, rowTextsChosen, nullptr },
        { "IWouldDoItAllOverAgain_RowRange", rangeSite, rowRangeAsked, nullptr },
        { "IWouldDoItAllOverAgain_RowRefill", s->componentSource, componentSourceRead,
          nullptr },
        { "IWouldDoItAllOverAgain_BoxFlag", boxSite, boxFlagChosen, nullptr },
        { "IWouldDoItAllOverAgain_WidgetFileRead", s->reader, widgetFileRead, nullptr },
    };
    if (!placeHooks(hooks, (int)_countof(hooks), noPartOneRow))
        return;
    InterlockedExchange(&global_rowOverridden, 1);
    InterlockedExchange(&global_rowOffered, 1);
}

static void installClassic(const ParsedPattern* found, const ParsedPattern* places,
                           uint64_t restore, const CallSearch* readerCalls) {
    const uint32_t stamp = loaderGameTimeDateStamp();
    if (stamp != AGAIN_PART_TWO_STAMP && stamp != AGAIN_PART_TWO_SECOND_STAMP) {
        writeLog("%s, and %s, since this build of the game is not one the mod knows",
                 noClassic, noSaveList);
        return;
    }
    nameRowParts();
    global_classicTextId = idOfName("MENU_CLASSIC");
    for (int s = 0; s < firstPlaythroughScripts; ++s)
        global_firstPlaythroughId[s] = idOfName(firstPlaythroughScript[s]);
    global_stunBombRecipe = idOfName("recipe-stun-bomb");
    global_smokeBombRecipe = idOfName("recipe-smoke-bomb");
    global_silencerRecipe = idOfName("recipe-silencer");
    global_improvedSilencers = idOfName("silencer-durability");
    global_playtimeNewGamePlusId = idOfName(playtimeNewGamePlusName);
    global_playtimeFullLoadoutId = idOfName(playtimeFullLoadoutName);
    global_playtimeClassicId = idOfName(playtimeClassicName);
    global_descriptionClassicId = idOfName(descriptionClassicName);
    global_modeDescriptionId = idOfName(modeDescriptionName);

    findCommonParts(found);
    global_classicOffered = installClassicOffer(found, onlyPlace(&places[savePlaceNewGameStep]),
                                                readerCalls);
    if (global_classicOffered) {
        InterlockedExchange(&global_rowOffered, 1);
        installSelectRow(found);
        global_locksFound = installLocks(found);
        global_scriptsFound = installScripts(found);
        installConfirmBoxes(found);
        installOffRecords(found, restore);
    }
    if (installTextAnswered(found)) {
        if (global_classicOffered) installDescription(found);
        installSaveList(found);
    }
}

static int snapshotMemoryReady(void) {
    const size_t raw = global_snapshotRawBytes;
    const size_t total = (AGAIN_SNAPSHOT_SLOTS + 1 + AGAIN_SNAPSHOT_COPIES_WRITTEN) * raw
                       + 3 * (size_t)AGAIN_SNAPSHOT_PACKED_MOST;
    unsigned char* block = (unsigned char*)VirtualAlloc(nullptr, total,
                                                        MEM_COMMIT | MEM_RESERVE,
                                                        PAGE_READWRITE);
    if (!block) return 0;
    for (int i = 0; i < AGAIN_SNAPSHOT_SLOTS; ++i) {
        global_snapshotSlot[i].raw = block;
        block += raw;
    }
    global_preparedBuffer = block;
    block += raw;
    global_backupBuffer = block;
    block += AGAIN_SNAPSHOT_COPIES_WRITTEN * raw;
    global_packedBuffer = block;
    block += AGAIN_SNAPSHOT_PACKED_MOST;
    global_carryBuffer = block;
    block += AGAIN_SNAPSHOT_PACKED_MOST;
    global_foundBuffer = block;
    return 1;
}

static void installSnapshots(const SnapshotSites* s, const char* missed) {
    const char* const off = "checkpoints are not kept at the chapter, encounter and cinematic "
                            "select start points, and every start is made as before";
    if (!s->knownBuild) {
        writeLog("%s, since this build of the game is not one the mod knows", off);
        return;
    }
    if (missed[0]) {
        writeLog("%s, since %s were not found as expected", off, missed);
        return;
    }
    global_snapshotLayout = s->layout;
    global_snapshotRawBytes = 0;
    for (int part = 0; part < AGAIN_SNAPSHOT_PARTS; ++part)
        global_snapshotRawBytes += s->layout->partBytes[part];
    if (!snapshotMemoryReady()) {
        writeLog("%s, since there was no memory for them", off);
        return;
    }
    global_checkpointObject = s->checkpoint;
    global_gameInfoAt = s->gameInfoTable;
    global_taskStateReset = (TaskStateReset)s->taskStateReset;
    for (int k = 0; k < s->commitReturns; ++k) global_commitReturn[k] = s->commitReturn[k];
    global_commitReturns = s->commitReturns;
    global_snapshotWaiting = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const HANDLE thread = global_snapshotWaiting
                        ? CreateThread(nullptr, 0, keepSnapshots, nullptr, 0, nullptr)
                        : nullptr;
    if (!thread) {
        writeLog("%s, since the mod's own thread for them could not be started (Windows "
                 "error %lu)", off, GetLastError());
        return;
    }
    CloseHandle(thread);
    InterlockedExchange(&global_snapshotsOn, 1);
    const HookPlace taking[] = {
        { "IWouldDoItAllOverAgain_CheckpointCommitted", s->commitEnd, checkpointCommitted,
          nullptr },
        { "IWouldDoItAllOverAgain_CheckpointCopied", s->copyEnd, checkpointCopied, nullptr },
    };
    const char* refused = hookRefused(taking, (int)_countof(taking));
    if (refused)
        writeLog("checkpoints are not kept at the select start points, since the loader "
                 "refused the hook %s", refused);
    else
        InterlockedExchange(&global_snapshotTaking, 1);
    const HookPlace starts[] = {
        { "IWouldDoItAllOverAgain_SnapshotFinding", s->create, snapshotFinding, nullptr },
        { "IWouldDoItAllOverAgain_SnapshotWriting", s->write, snapshotWriting, nullptr },
    };
    refused = hookRefused(starts, (int)_countof(starts));
    if (refused)
        writeLog("the checkpoints kept are not used at chapter, encounter and cinematic select "
                 "starts, since the loader refused the hook %s", refused);
    else
        InterlockedExchange(&global_snapshotStarts, 1);
}

static void installUpgradeFix(const UpgradeFixSites* f, const char* missed) {
    const char* const off = "encounters and cinematics chosen without a kept checkpoint start "
                            "with their chapter's weapon upgrades and skills, not those the "
                            "game's own Encounter or Cinematic Select gives";
    if (missed[0]) {
        writeLog("%s, since %s were not found as expected", off, missed);
        return;
    }
    const HookPlace hooks[] = {
        { "IWouldDoItAllOverAgain_SelectionModeRestoring", f->restoring,
          selectionModeRestoring, nullptr },
        { "IWouldDoItAllOverAgain_UpgradeGateTested", f->gateTest, upgradeGateTested, nullptr },
        { "IWouldDoItAllOverAgain_UpgradeGatePassed", f->gatePassed, upgradeGatePassed, nullptr },
    };
    if (!placeHooks(hooks, (int)_countof(hooks), off)) return;
    global_inventorySetClear = (RecordPartClear)f->inventorySetClear;
    global_itemChoiceClear = (RecordPartClear)f->itemChoiceClear;
    global_meleeWeaponClear = (RecordPartClear)f->meleeWeaponClear;
    global_weaponUpgradeClear = (RecordPartClear)f->weaponUpgradeClear;
    global_recordLayout = f->recordLayout;
    global_createGameInfoRegister = f->createGameInfoRegister;
    global_createNewGamePlusAt = f->newGamePlusAt;
    global_gameplayPartAt = f->gameplayAt;
    InterlockedExchange(&global_upgradeFixPlaced, 1);
}

static void installCarry(const CarrySites* c, const char* missed) {
    global_carriedWords = global_game == AGAIN_GAME_PART_ONE ? partOneCarriedWords
                                                             : partTwoCarriedWords;
    char off[256];
    formatInto(off, sizeof(off), "New Game Plus select starts are made with the %s of their "
               "chapter's record or kept checkpoint, not the completed game's",
               global_carriedWords);
    if (missed[0]) {
        writeLog("%s, since %s were not found as expected", off, missed);
        return;
    }
    global_carrySites = *c;
    const HookPlace hooks[] = {
        { "IWouldDoItAllOverAgain_CarryCreated", c->create, carryCreated, nullptr },
        { "IWouldDoItAllOverAgain_CarryTaken", c->take, carryTaken, nullptr },
        { "IWouldDoItAllOverAgain_CarryWritten", c->write, carryWritten, nullptr },
        { "IWouldDoItAllOverAgain_CarrySpawned", c->spawn, carrySpawned, nullptr },
    };
    if (!placeHooks(hooks, (int)_countof(hooks), off)) return;
    InterlockedExchange(&global_carryPlaced, 1);
}

static void installUnplayedSets(const UpgradeFixSites* f, uint64_t startRecordId) {
    static const char* const off = "a start whose chapter record the game builds anew keeps the "
                                   "inventory sets the game builds for both characters, so one "
                                   "may later be given the other's weapons and items";
    if (!global_carryPlaced) {
        writeLog("%s, since the carry at New Game Plus select starts is not in place", off);
        return;
    }
    char missed[256];
    missed[0] = 0;
    if (!f->inventorySetClear || !f->itemChoiceClear || !f->meleeWeaponClear)
        addToList(missed, sizeof(missed), "the game's reset of an inventory set");
    if (!global_playerCharacter || !global_inventorySet)
        addToList(missed, sizeof(missed), "the character and inventory set of a task");
    if (!global_orderedList)
        addToList(missed, sizeof(missed), "the story's ordered list of tasks");
    if (!codeMatches(startRecordId, partTwoStartRecordIdCode))
        addToList(missed, sizeof(missed), "the game's start record of a chapter's task");
    if (missed[0]) {
        writeLog("%s, since %s were not found as expected", off, missed);
        return;
    }
    global_startRecordIdOf = (StartRecordIdGetter)startRecordId;
    global_unplayedSetClear = (RecordPartClear)f->inventorySetClear;
    global_unplayedChoiceClear = (RecordPartClear)f->itemChoiceClear;
    global_unplayedMeleeClear = (RecordPartClear)f->meleeWeaponClear;
    InterlockedExchange(&global_unplayedSetsPlaced, 1);
}

static int leadsTo(uint64_t function, uint64_t target) {
    unsigned char opening = 0;
    return function && target
        && (function == target
            || (readGameBytes(function, &opening, 1) && opening == AGAIN_JUMP
                && ripTarget(function, 1, AGAIN_JUMP_BYTES) == target));
}

static void findNewGamePlusResets(uint64_t mainChoice, uint64_t mainMelee, uint64_t otherChoice,
                                  uint64_t otherMelee, const char* mainMeleeCode,
                                  const UpgradeFixSites* fix, CarrySites* c) {
    if (!leadsTo(mainChoice, fix->itemChoiceClear) || otherChoice != fix->itemChoiceClear
        || otherMelee != fix->meleeWeaponClear || !codeMatches(mainMelee, mainMeleeCode))
        return;
    for (int k = 0; k < AGAIN_RECORD_SETS; ++k) {
        c->itemChoiceReset[k] = k ? otherChoice : mainChoice;
        c->meleeWeaponReset[k] = k ? otherMelee : mainMelee;
    }
}

static void findPartOneCarry(const ParsedPattern* trimCall, uint64_t create, uint64_t write,
                             uint64_t populate, const UpgradeFixSites* fix, CarrySites* c,
                             char* missed, size_t room) {
    memset(c, 0, sizeof(*c));
    missed[0] = 0;
    const RecordLayout* r = &partOneRecordLayout;
    c->recordLayout = r;
    c->copyBytes = partOneSnapshotLayout.partBytes[AGAIN_SNAPSHOT_GAMEPLAY];
    c->recordBytes = partOneSnapshotLayout.recordBytes;
    c->newGamePlusAt = partOneSnapshotLayout.newGamePlusAt;
    c->newGamePlusModes = partOneSnapshotLayout.newGamePlusModes;
    c->gameInfoRegister = AGAIN_NO_REGISTER;
    c->characterRegister = LOADER_REGISTER_R15;
    c->objectRegister = LOADER_REGISTER_RSI;
    c->recordRegister = AGAIN_NO_REGISTER;
    if (!create
        || !codeHoldsValue(create + AGAIN_PART_ONE_CREATE_MODE, partOneCreateModeCode,
                           partOneSnapshotLayout.newGamePlusAt, sizeof(uint32_t))
        || !codeMatches(create + AGAIN_PART_ONE_CREATE_MODE_STORE, createModeStoreCode))
        addToList(missed, room, "chapter select's creation of its save");
    else {
        c->take = create;
        c->gameInfoRegister = LOADER_REGISTER_RDI;
    }
    if (!write) addToList(missed, room, "the end of chapter select's creation of its save");
    else c->write = write;
    const uint64_t call = onlyPlace(trimCall);
    const uint64_t trim = call ? callTarget(call + AGAIN_PART_ONE_TRIM_CALL) : 0;
    if (!trim || !codeMatches(trim, partOneTrimEntryCode))
        addToList(missed, room, "the game's trim of an inventory set for New Game Plus");
    else
        c->trim = trim;
    if (trim
        && codeMatches(call - AGAIN_PART_ONE_NEW_GAME_PLUS_STRIDES, partOneNewGamePlusStridesCode)
        && codeMatches(call + AGAIN_PART_ONE_NEW_GAME_PLUS_CODE, partOneNewGamePlusResetCode))
        findNewGamePlusResets(callTarget(call + AGAIN_PART_ONE_NEW_GAME_PLUS_MAIN_CHOICE),
                              callTarget(call + AGAIN_PART_ONE_NEW_GAME_PLUS_MAIN_MELEE),
                              callTarget(call + AGAIN_PART_ONE_NEW_GAME_PLUS_OTHER_CHOICE),
                              callTarget(call + AGAIN_PART_ONE_NEW_GAME_PLUS_OTHER_MELEE),
                              partOneMainMeleeResetCode, fix, c);
    if (call && codeMatches(call + AGAIN_PART_ONE_SILENCER_CODE, partOneSilencerStripCode))
        c->silencerStrip = callTarget(call + AGAIN_PART_ONE_SILENCER_CALL);
    if (!c->silencerStrip)
        addToList(missed, room, "the game's removal of the silencer at its New Game Plus start");
    const uint64_t gameplay = global_gameSaveAt ? global_gameSaveAt + AGAIN_CHECKPOINT_GAMEPLAY
                                                : 0;
    unsigned nodeAt = 0;
    if (!populate || !gameplay
        || !readGameBytes(populate + AGAIN_PART_ONE_POPULATE_NODE, &nodeAt, sizeof(nodeAt))
        || nodeAt >= 0x100000
        || !codeHoldsValue(populate + AGAIN_PART_ONE_POPULATE_NODE_AGAIN, partOneNodeAgainCode,
                           nodeAt, sizeof(uint32_t))
        || !codeMatches(populate + AGAIN_PART_ONE_POPULATE_AFTER_CODE, partOneAfterBuildCode)
        || !siteUsable(populate + AGAIN_PART_ONE_POPULATE_AFTER_BUILD, partOneAfterBuildSiteCode,
                       5))
        addToList(missed, room, "the end of the player's inventory build");
    else {
        c->spawn = populate + AGAIN_PART_ONE_POPULATE_AFTER_BUILD;
        c->gameplayAt = gameplay;
        c->nodeAt = nodeAt;
    }
    if (!fix->itemChoiceClear || !fix->meleeWeaponClear || !fix->weaponUpgradeClear
        || r->setBytes != AGAIN_SET_BYTES || c->recordBytes > AGAIN_PLAYER_RECORD_MOST)
        addToList(missed, room, "the parts of a player record");
}

static void findPartTwoCarry(uint64_t create, uint64_t restore, uint64_t write,
                             uint64_t populate, uint64_t gameplayAt,
                             const ParsedPattern* newGamePlusReset, const UpgradeFixSites* fix,
                             CarrySites* c, char* missed, size_t room) {
    memset(c, 0, sizeof(*c));
    missed[0] = 0;
    const RecordLayout* r = &partTwoRecordLayout;
    c->recordLayout = r;
    c->copyBytes = partTwoSnapshotLayout.partBytes[AGAIN_SNAPSHOT_GAMEPLAY];
    c->recordBytes = partTwoSnapshotLayout.recordBytes;
    c->newGamePlusAt = partTwoSnapshotLayout.newGamePlusAt;
    c->newGamePlusModes = partTwoSnapshotLayout.newGamePlusModes;
    c->gameInfoRegister = AGAIN_NO_REGISTER;
    c->characterRegister = LOADER_REGISTER_RBP;
    c->objectRegister = LOADER_REGISTER_R14;
    c->recordRegister = LOADER_REGISTER_RDX;
    if (!create) addToList(missed, room, "chapter select's creation of its save");
    else c->create = create;
    const uint64_t take = restore ? restore + AGAIN_PART_TWO_TAKE_SITE : 0;
    if (!take || !write || write != restore + AGAIN_PART_TWO_RESTORE_SITE
        || !siteUsable(take, partTwoTakeCode, 6) || !callTarget(restore + AGAIN_PART_TWO_TAKE_CALL))
        addToList(missed, room, "the creation's lookup of the chapter's record");
    else {
        c->take = take;
        c->write = write;
    }
    unsigned nodeAt = 0;
    const uint64_t build = populate ? callTarget(populate + AGAIN_PART_TWO_POPULATE_BUILD_CALL) : 0;
    const uint64_t copy = populate ? callTarget(populate + AGAIN_PART_TWO_POPULATE_COPY_CALL) : 0;
    if (!inData(gameplayAt) || !build || !copy
        || callTarget(build + AGAIN_PART_TWO_BUILD_COPY_CALL) != copy
        || !readGameBytes(populate + AGAIN_PART_TWO_POPULATE_NODE, &nodeAt, sizeof(nodeAt))
        || nodeAt >= 0x100000
        || !codeHoldsValue(populate + AGAIN_PART_TWO_POPULATE_NODE_AGAIN, partTwoNodeAgainCode,
                           nodeAt, sizeof(uint32_t))
        || !codeMatches(populate + AGAIN_PART_TWO_POPULATE_SPAWN_CODE, partTwoSpawnCode)
        || !codeHoldsValue(populate + AGAIN_PART_TWO_POPULATE_RECORD, recordStrideCode,
                           c->recordBytes, sizeof(uint32_t))
        || ripTarget(populate + AGAIN_PART_TWO_POPULATE_GAMEPLAY, 3, 7) != gameplayAt
        || !siteUsable(populate + AGAIN_PART_TWO_POPULATE_SPAWN, partTwoSpawnSiteCode, 5))
        addToList(missed, room, "the player's spawn after the game's inventory build");
    else {
        c->spawn = populate + AGAIN_PART_TWO_POPULATE_SPAWN;
        c->gameplayAt = gameplayAt;
        c->nodeAt = nodeAt;
    }
    if (!fix->inventorySetClear || !fix->itemChoiceClear || !fix->meleeWeaponClear
        || !fix->weaponUpgradeClear || r->setBytes != AGAIN_SET_BYTES
        || c->recordBytes > AGAIN_PLAYER_RECORD_MOST)
        addToList(missed, room, "the parts of a player record");
    const uint64_t reset = onlyPlace(newGamePlusReset);
    if (reset && fix->inventorySetClear
        && callTarget(reset + AGAIN_PART_TWO_NEW_GAME_PLUS_OTHER_SET) == fix->inventorySetClear)
        findNewGamePlusResets(callTarget(reset + AGAIN_PART_TWO_NEW_GAME_PLUS_MAIN_CHOICE),
                              callTarget(reset + AGAIN_PART_TWO_NEW_GAME_PLUS_MAIN_MELEE),
                              callTarget(reset + AGAIN_PART_TWO_NEW_GAME_PLUS_OTHER_CHOICE),
                              callTarget(reset + AGAIN_PART_TWO_NEW_GAME_PLUS_OTHER_MELEE),
                              partTwoMainMeleeResetCode, fix, c);
    const uint64_t strip = reset && codeMatches(reset + AGAIN_PART_TWO_SILENCER_CODE,
                                                 partTwoSilencerStripCode)
                         ? callTarget(reset + AGAIN_PART_TWO_SILENCER_CALL) : 0;
    const uint64_t drop = reset ? callTarget(reset + AGAIN_PART_TWO_SILENCER_ITEM_CALL) : 0;
    if (codeMatches(strip, partTwoSilencerStripEntryCode)
        && codeMatches(drop, partTwoSilencerItemCode)) {
        c->silencerStrip = strip;
        c->silencerDrop = drop;
    }
    if (!c->silencerStrip || !c->silencerDrop)
        addToList(missed, room, "the game's removal of the silencer at its New Game Plus start");
}

static void findPartOneSnapshots(const ParsedPattern* commitEnd, const ParsedPattern* taskStart,
                                 const ParsedPattern* join, uint64_t create, SnapshotSites* s,
                                 char* missed, size_t room) {
    memset(s, 0, sizeof(*s));
    missed[0] = 0;
    s->layout = &partOneSnapshotLayout;
    s->knownBuild = loaderGameTimeDateStamp() == AGAIN_PART_ONE_STAMP;
    const uint64_t checkpoint = global_gameSaveAt;
    if (!checkpoint) addToList(missed, room, "the game's checkpoint");
    else s->checkpoint = checkpoint;
    if (!inData(global_selectionModeAt)) addToList(missed, room, "the game's selection mode");
    const uint64_t end = onlyPlace(commitEnd);
    const uint64_t story = callTarget(end ? end + AGAIN_PART_ONE_COMMIT_STORY : 0);
    const uint64_t decision = callTarget(end ? end + AGAIN_PART_ONE_COMMIT_DECISION : 0);
    const uint64_t table = codeMatches(decision, autosaveDecisionCode)
        ? gameInfoTableOf(callTarget(decision + AGAIN_PART_ONE_DECISION_GETTER)) : 0;
    if (!end || !s->checkpoint
        || ripTarget(end + AGAIN_PART_ONE_COMMIT_STATISTICS, 3, 7)
               != checkpoint + snapshotPartAt[AGAIN_SNAPSHOT_STATISTICS]
        || !codeMatches(story, storyGetterCode) || ripTarget(story, 2, 6) != global_storyNowAt
        || !inData(table) || (global_gameInfoAt && global_gameInfoAt != table)
        || !siteUsable(end + AGAIN_PART_ONE_COMMIT_END_SITE, partOneCommitEndCode, 5))
        addToList(missed, room, "the end of the game's checkpoint commit");
    else {
        s->commitEnd = end + AGAIN_PART_ONE_COMMIT_END_SITE;
        s->gameInfoTable = table;
    }
    const uint64_t start = onlyPlace(taskStart);
    const uint64_t commit = callTarget(start ? start + AGAIN_PART_ONE_TASK_START_CALL : 0);
    if (!commit || callTarget(start + AGAIN_PART_ONE_TASK_START_CALL_SECOND) != commit
        || !codeMatches(commit, partOneCommitEntryCode) || !s->commitEnd
        || s->commitEnd - commit != AGAIN_PART_ONE_COMMIT_FROM_ENTRY)
        addToList(missed, room, "a task start's checkpoint");
    else {
        s->commitReturn[0] = start + AGAIN_PART_ONE_TASK_START_CALL + AGAIN_CALL_BYTES;
        s->commitReturns = 1;
    }
    const uint64_t place = onlyPlace(join);
    const uint64_t site = place ? place + AGAIN_PART_ONE_JOIN_SITE : 0;
    const uint64_t reset = site ? callTarget(site - AGAIN_PART_ONE_JOIN_RESET_CALL) : 0;
    if (!site || !s->checkpoint
        || !codeMatches(site - AGAIN_PART_ONE_JOIN_TASKS_CODE, partOneJoinTasksCode)
        || ripTarget(site - AGAIN_PART_ONE_JOIN_TASKS_READ, 3, 7)
               != checkpoint + snapshotPartAt[AGAIN_SNAPSHOT_TASK_STATES]
        || !reset || callTarget(site - AGAIN_PART_ONE_JOIN_RESET_CALL_SECOND) != reset
        || !callTarget(site - AGAIN_PART_ONE_JOIN_RESTORE_CALL)
        || ripTarget(site - AGAIN_PART_ONE_JOIN_GAMEPLAY_READ, 3, 7)
               != checkpoint + snapshotPartAt[AGAIN_SNAPSHOT_GAMEPLAY]
        || !siteUsable(site, partOneCreateJoinCode, 5))
        addToList(missed, room, "the end of chapter select's creation of its save");
    else {
        s->write = site;
        s->taskStateReset = reset;
    }
    if (!create) addToList(missed, room, "chapter select's creation of its save");
    else s->create = create;
    if (!inData(global_storyNowAt) || !inData(global_leftBehindValueAt))
        addToList(missed, room, "the story being played");
    if (!global_modFolderPath[0]) addToList(missed, room, "the mod's folder");
}

static void findPartTwoSnapshots(const ParsedPattern* commitEnd, const ParsedPattern* parts,
                                 const ParsedPattern* copyEnd,
                                 const ParsedPattern* const* commitCalls,
                                 uint64_t commitEntry, uint64_t create, uint64_t write,
                                 SnapshotSites* s, char* missed, size_t room) {
    memset(s, 0, sizeof(*s));
    missed[0] = 0;
    s->layout = &partTwoSnapshotLayout;
    const uint32_t stamp = loaderGameTimeDateStamp();
    s->knownBuild = stamp == AGAIN_PART_TWO_STAMP || stamp == AGAIN_PART_TWO_SECOND_STAMP;
    const uint64_t checks = onlyPlace(parts);
    const uint64_t first = checks ? ripTarget(checks + AGAIN_PART_TWO_PARTS_FIRST_READ, 3, 7) : 0;
    const uint64_t save = first ? first - snapshotPartAt[AGAIN_SNAPSHOT_GAMEPLAY] : 0;
    int laidOut = checks && commitEntry && checks - AGAIN_PART_TWO_PARTS_FROM_COMMIT == commitEntry
               && inData(save)
               && (!global_checkpointAt || global_checkpointAt == first);
    for (int i = 1; laidOut && i < AGAIN_CHECKPOINT_POINTERS; ++i)
        laidOut = ripTarget(checks + AGAIN_PART_TWO_PARTS_FIRST_READ
                                + (uint64_t)(AGAIN_PART_TWO_PARTS_READ_STRIDE * i), 3, 7)
               == first + 8ull * (uint64_t)i;
    if (!laidOut) addToList(missed, room, "the game's checkpoint");
    else s->checkpoint = save;
    if (!inData(global_selectionModeAt)) addToList(missed, room, "the game's selection mode");
    const uint64_t end = onlyPlace(commitEnd);
    const uint64_t story = callTarget(end ? end + AGAIN_PART_TWO_COMMIT_STORY_CALL : 0);
    const uint64_t table =
        gameInfoTableOf(callTarget(end ? end + AGAIN_PART_TWO_COMMIT_INFO_CALL : 0));
    if (!end || !s->checkpoint
        || ripTarget(end + AGAIN_PART_TWO_COMMIT_TASKS_READ, 3, 7)
               != save + snapshotPartAt[AGAIN_SNAPSHOT_TASK_STATES]
        || ripTarget(end + AGAIN_PART_TWO_COMMIT_STATISTICS_READ, 3, 7)
               != save + snapshotPartAt[AGAIN_SNAPSHOT_STATISTICS]
        || !codeMatches(story, storyGetterCode) || ripTarget(story, 2, 6) != global_storyNowAt
        || !inData(table) || (global_gameInfoAt && global_gameInfoAt != table)
        || !siteUsable(end + AGAIN_PART_TWO_COMMIT_END_SITE, partTwoCommitEndCode, 5))
        addToList(missed, room, "the end of the game's checkpoint commit");
    else {
        s->commitEnd = end + AGAIN_PART_TWO_COMMIT_END_SITE;
        s->gameInfoTable = table;
    }
    const uint64_t copy = onlyPlace(copyEnd);
    if (!copy || !s->checkpoint
        || ripTarget(copy + AGAIN_PART_TWO_COPY_STATISTICS_READ, 3, 7)
               != save + snapshotPartAt[AGAIN_SNAPSHOT_STATISTICS]
        || !siteUsable(copy + AGAIN_PART_TWO_COPY_END_SITE, partTwoCopyEndCode, 5))
        addToList(missed, room, "the end of the game's copy of a checkpoint");
    else
        s->copyEnd = copy + AGAIN_PART_TWO_COPY_END_SITE;
    static const int callAt[AGAIN_COMMIT_RETURNS_MOST] = {
        AGAIN_PART_TWO_SLOT_ONE_CALL, AGAIN_PART_TWO_SLOT_ZERO_CALL, AGAIN_PART_TWO_REQUEST_CALL,
    };
    int returns = 0;
    for (int k = 0; k < AGAIN_COMMIT_RETURNS_MOST; ++k) {
        const uint64_t at = onlyPlace(commitCalls[k]);
        if (at && commitEntry && callTarget(at + (uint64_t)callAt[k]) == commitEntry)
            s->commitReturn[returns++] = at + (uint64_t)callAt[k] + AGAIN_CALL_BYTES;
    }
    if (returns != AGAIN_COMMIT_RETURNS_MOST)
        addToList(missed, room, "the game's calls of its checkpoint commit");
    else
        s->commitReturns = returns;
    if (!create) addToList(missed, room, "chapter select's creation of its save");
    else s->create = create;
    if (!write) addToList(missed, room, "the creation's restore point");
    else s->write = write;
    const uint64_t taskStates = save + snapshotPartAt[AGAIN_SNAPSHOT_TASK_STATES];
    const uint64_t reset = write ? callTarget(write - AGAIN_PART_TWO_RESET_CALL) : 0;
    if (!write || !s->checkpoint
        || !codeMatches(write - AGAIN_PART_TWO_RESET_CALLS_CODE, partTwoResetCallsCode)
        || ripTarget(write - AGAIN_PART_TWO_RESET_TASKS_READ, 3, 7) != taskStates
        || ripTarget(write - AGAIN_PART_TWO_RESET_TASKS_READ_SECOND, 3, 7) != taskStates
        || !codeHoldsValue(write - AGAIN_PART_TWO_RESET_SECOND_COPY, secondCopyCode,
                           partTwoSnapshotLayout.partBytes[AGAIN_SNAPSHOT_TASK_STATES],
                           sizeof(uint32_t))
        || !reset || callTarget(write - AGAIN_PART_TWO_RESET_CALL_SECOND) != reset
        || !codeMatches(reset, partTwoTaskResetEntryCode)
        || !codeHoldsValue(reset + AGAIN_PART_TWO_TASK_RESET_COUNT, taskResetCountCode,
                           AGAIN_PART_TWO_TASK_STATES_COUNT, sizeof(uint32_t)))
        addToList(missed, room, "the game's task reset in chapter select's creation");
    else
        s->taskStateReset = reset;
    if (!inData(global_storyNowAt))
        addToList(missed, room, "the story being played");
    if (!global_modFolderPath[0]) addToList(missed, room, "the mod's folder");
}

static void findPartOneUpgradeFix(const ParsedPattern* recordReset, uint64_t populate,
                                  uint64_t built, uint64_t create, UpgradeFixSites* f,
                                  char* missed, size_t room) {
    memset(f, 0, sizeof(*f));
    missed[0] = 0;
    f->createGameInfoRegister = AGAIN_NO_REGISTER;
    f->recordLayout = &partOneRecordLayout;
    const RecordLayout* r = &partOneRecordLayout;
    const uint64_t reset = onlyPlace(recordReset);
    struct Held { int at; const char* code; uint32_t value; size_t bytes; };
    const Held held[] = {
        { 0x1B, "C7 41", r->healthAt, 1 },
        { 0x1B, "C7 41 ??", r->startingHealth, 4 },
        { 0x22, "48 8D B9", r->setHeldAt, 4 },
        { 0x29, "41 BF", AGAIN_RECORD_SETS, 4 },
        { 0x2F, "48 8D B1", r->meleeWeaponsAt, 4 },
        { 0x36, "48 8D A9", r->itemChoicesAt, 4 },
        { 0x3D, "4C 8D 71", r->setsAt, 1 },
        { 0x43, "41 B8", r->setBytes, 4 },
        { 0x64, "49 81 C6", r->setBytes, 4 },
        { 0x6E, "48 81 C5", r->itemChoiceBytes, 4 },
        { 0x75, "48 83 EE", (0x100u - r->meleeWeaponBytes) & 0xFFu, 1 },
        { 0x7F, "48 8D BB", r->pendingAt + r->pendingPartAt[2], 4 },
        { 0x86, "48 8D B3", r->skillsAt, 4 },
        { 0x8D, "48 8D AB", r->weaponUpgradesAt, 4 },
        { 0x94, "45 8D 77", AGAIN_RECORD_BLOCKS, 1 },
        { 0xA6, "48 8D 4E", 0x20, 1 },
        { 0xAE, "44 8D 42", r->skillBytes - 0x20, 1 },
        { 0xBA, "83 A7", r->pendingPartAt[0] - r->pendingPartAt[2], 4 },
        { 0xC1, "48 8D 8F", r->pendingPartAt[1] - r->pendingPartAt[2], 4 },
        { 0xCA, "41 B8", r->pendingPartBytes[1], 4 },
        { 0xD8, "48 8D B6", r->skillBytes, 4 },
        { 0xDF, "48 83 67", r->pendingPartAt[3] - r->pendingPartAt[2], 1 },
        { 0xE4, "48 81 C5", r->weaponUpgradeBytes, 4 },
        { 0xEB, "83 67", r->pendingPartAt[5] - r->pendingPartAt[2], 1 },
        { 0xEF, "83 67", r->pendingPartAt[4] - r->pendingPartAt[2], 1 },
        { 0xF3, "48 8D BF", r->pendingBytes, 4 },
    };
    struct Code { int at; const char* code; };
    const Code codes[] = {
        { 0x49, "49 8B CE E8" }, { 0x51, "48 8B CD E8" }, { 0x59, "48 8B CE E8" },
        { 0x61, "C6 07 00" }, { 0x98, "48 8B CD E8" }, { 0xAA, "C5 FC 11 06" },
        { 0xD5, "83 27 00" },
    };
    int laidOut = reset != 0;
    for (const Held& one : held)
        laidOut = laidOut && codeHoldsValue(reset + (uint64_t)one.at, one.code, one.value,
                                            one.bytes);
    for (const Code& one : codes)
        laidOut = laidOut && codeMatches(reset + (uint64_t)one.at, one.code);
    if (laidOut) {
        f->itemChoiceClear = callTarget(reset + AGAIN_PART_ONE_RESET_ITEM_CHOICE_CALL);
        f->meleeWeaponClear = callTarget(reset + AGAIN_PART_ONE_RESET_MELEE_CALL);
        f->weaponUpgradeClear = callTarget(reset + AGAIN_PART_ONE_RESET_UPGRADE_CALL);
    }
    if (!reset)
        addToList(missed, room, "the game's reset of a player record");
    else if (!f->itemChoiceClear || !f->meleeWeaponClear || !f->weaponUpgradeClear)
        addToList(missed, room, "the parts of a player record the game's reset clears");
    if (!built
        || !codeHoldsValue(built + AGAIN_PART_ONE_BUILDER_SET_HELD, partOneSetHeldCode,
                           r->setHeldAt, sizeof(uint32_t)))
        addToList(missed, room,
                  "the game's inventory build's test of whether the started set holds data");
    if (!built
        || !codeHoldsValue(built + AGAIN_PART_ONE_BUILDER_UPGRADE_PAIR, partOneUpgradePairCode,
                           r->weaponUpgradeBytes, sizeof(uint32_t))
        || !codeHoldsValue(built + AGAIN_PART_ONE_BUILDER_UPGRADE_LIST, partOneUpgradeListCode,
                           r->weaponUpgradesAt, sizeof(uint32_t)))
        addToList(missed, room, "the game's pairing of inventory sets with upgrade lists");
    if (create
        && codeHoldsValue(create + AGAIN_PART_ONE_CREATE_MODE, partOneCreateModeCode,
                          partOneSnapshotLayout.newGamePlusAt, sizeof(uint32_t))
        && codeMatches(create + AGAIN_PART_ONE_CREATE_MODE_STORE, createModeStoreCode)) {
        f->createGameInfoRegister = LOADER_REGISTER_RDI;
        f->newGamePlusAt = partOneSnapshotLayout.newGamePlusAt;
    } else
        addToList(missed, room, "the New Game Plus mode of a start");
    const uint64_t gameplay = global_gameSaveAt ? global_gameSaveAt + AGAIN_CHECKPOINT_GAMEPLAY
                                                : 0;
    if (!populate || !gameplay || !inData(global_selectionModeAt) || !global_playerCharacter
        || !codeMatches(populate + AGAIN_PART_ONE_POPULATE_AFTER_CODE, partOneAfterBuildCode)
        || !siteUsable(populate + AGAIN_PART_ONE_POPULATE_AFTER_BUILD, partOneAfterBuildSiteCode,
                       5))
        addToList(missed, room, "the end of the player's inventory build");
    else {
        f->gameplayAt = gameplay;
        f->restoring = populate + AGAIN_PART_ONE_POPULATE_AFTER_BUILD;
    }
    const uint64_t build = callTarget(populate ? populate + AGAIN_PART_ONE_POPULATE_BUILD_CALL : 0);
    const uint64_t recordCopy =
        callTarget(populate ? populate + AGAIN_PART_ONE_POPULATE_COPY_CALL : 0);
    const uint32_t copyBytes = partOneSnapshotLayout.partBytes[AGAIN_SNAPSHOT_GAMEPLAY];
    if (!build || !recordCopy
        || !codeHoldsValue(build + AGAIN_PART_ONE_BUILD_RECORD, partOneBuildRecordCode,
                           partOneSnapshotLayout.recordBytes, sizeof(uint32_t))
        || !codeHoldsValue(build + AGAIN_PART_ONE_BUILD_COPY_ONE, partOneBuildCopyOneCode,
                           copyBytes, sizeof(uint32_t))
        || !codeHoldsValue(build + AGAIN_PART_ONE_BUILD_GAMEPLAY, partOneBuildGameplayCode,
                           snapshotPartAt[AGAIN_SNAPSHOT_GAMEPLAY], 1)
        || !callTarget(build + AGAIN_PART_ONE_BUILD_FILL_CALL)
        || !codeHoldsValue(build + AGAIN_PART_ONE_BUILD_COPY_ZERO, partOneBuildCopyZeroCode,
                           copyBytes, sizeof(uint32_t))
        || callTarget(build + AGAIN_PART_ONE_BUILD_COPY_CALL) != recordCopy)
        addToList(missed, room, "the player's record in the game's inventory build");
}

static void findPartTwoUpgradeFix(const ParsedPattern* gatePattern,
                                  const ParsedPattern* recordReset, uint64_t builder,
                                  uint64_t asked, uint64_t gameplayAt, uint64_t create,
                                  UpgradeFixSites* f, char* missed, size_t room) {
    memset(f, 0, sizeof(*f));
    missed[0] = 0;
    f->createGameInfoRegister = AGAIN_NO_REGISTER;
    f->recordLayout = &partTwoRecordLayout;
    const uint64_t reset = onlyPlace(recordReset);
    if (reset && codeMatches(reset + AGAIN_PART_TWO_RESET_SETS_CODE, partTwoRecordSetsCode)
        && codeMatches(reset + AGAIN_PART_TWO_RESET_LISTS_CODE, partTwoRecordListsCode)) {
        f->inventorySetClear = callTarget(reset + AGAIN_PART_TWO_RESET_SET_CALL);
        f->itemChoiceClear = callTarget(reset + AGAIN_PART_TWO_RESET_ITEM_CHOICE_CALL);
        f->meleeWeaponClear = callTarget(reset + AGAIN_PART_TWO_RESET_MELEE_CALL);
        f->weaponUpgradeClear = callTarget(reset + AGAIN_PART_TWO_RESET_UPGRADE_CALL);
    }
    if (!reset)
        addToList(missed, room, "the game's reset of a player record");
    else if (!f->inventorySetClear || !f->itemChoiceClear || !f->meleeWeaponClear
             || !f->weaponUpgradeClear)
        addToList(missed, room, "the parts of a player record the game's reset clears");
    if (!inData(gameplayAt) || !builder
        || !codeMatches(builder - AGAIN_PART_TWO_BUILDER_CHARACTER_STORE,
                        partTwoBuilderCharacterCode))
        addToList(missed, room, "the player's record in the game's inventory build");
    else
        f->gameplayAt = gameplayAt;
    const uint64_t gate = onlyPlace(gatePattern);
    unsigned char skip = 0;
    if (!gate || !builder || gate <= builder
        || gate - builder >= AGAIN_PART_TWO_GATE_FROM_BUILDER_MOST
        || !readGameBytes(gate + AGAIN_PART_TWO_GATE_SKIP, &skip, 1)
        || skip != AGAIN_PART_TWO_GATE_SKIP_BYTE || !inData(asked)
        || ripTarget(gate + AGAIN_PART_TWO_GATE_TEST, 2, 7) != asked
        || asked != global_selectionModeAt
        || !siteUsable(gate + AGAIN_PART_TWO_GATE_TEST, partTwoGateTestCode, 7)
        || !siteUsable(gate + AGAIN_PART_TWO_GATE_PASSED, partTwoGatePassedCode, 5))
        addToList(missed, room, "the game's test of Encounter Select in its inventory build");
    else {
        f->gateTest = gate + AGAIN_PART_TWO_GATE_TEST;
        f->gatePassed = gate + AGAIN_PART_TWO_GATE_PASSED;
    }
    const uint64_t skipped = gate ? ripTarget(gate + AGAIN_PART_TWO_GATE_NOT_ENCOUNTERS, 2, 6) : 0;
    if (!codeMatches(skipped, partTwoPendingPairCode))
        addToList(missed, room, "the game's pairing of inventory sets with upgrade lists");
    if (create
        && codeHoldsValue(create + AGAIN_PART_TWO_CREATE_MODE, partTwoCreateModeCode,
                          partTwoSnapshotLayout.newGamePlusAt, sizeof(uint32_t))
        && codeMatches(create + AGAIN_PART_TWO_CREATE_MODE_STORE, createModeStoreCode)) {
        f->createGameInfoRegister = LOADER_REGISTER_R15;
        f->newGamePlusAt = partTwoSnapshotLayout.newGamePlusAt;
    } else
        addToList(missed, room, "the New Game Plus mode of a start");
}

static void installPartOne(void) {
    const char* texts[] = {
        partOneChoicePattern, partOneStepEightPattern, partOneCreatePattern,
        partOneStartStatePattern, partOneModeListPattern, partOneStoryNowPattern,
        partOneOrderedPattern, partOneGiveAllChaptersPattern,
        partOneGiveAllEncountersPattern, partOnePopulatePattern,
        partOneBuilderPattern, partOneCommitEndPattern, partOneTaskStartCommitPattern,
        partOneCreateJoinPattern, partOneRecordResetPattern, partOneTrimCallPattern,
        partOneRecordsEmptyPattern, partOneRowHiddenPattern, partOnePagePushPattern,
        partOneRowTextsPattern, partOneRowRangePattern, partOneComponentUpdatePattern,
        partOneBoxFlagPattern,
    };
    enum { CHOICE, STEP_EIGHT, CREATE, START, MODE_LIST, STORY_NOW, ORDERED,
           GIVE_CHAPTERS, GIVE_ENCOUNTERS, POPULATE, BUILDER, COMMIT_END,
           TASK_START_COMMIT, CREATE_JOIN, RECORD_RESET, TRIM_CALL, recordsEmpty,
           rowHidden, pagePush, rowTexts, rowRange, componentUpdate, boxFlag, COUNT };
    ParsedPattern* p = (ParsedPattern*)calloc(COUNT + savePlaceCount, sizeof(ParsedPattern));
    if (!p) {
        writeLog("there was no memory to search the game's code, so %s does "
                 "nothing", modTitle);
        return;
    }
    for (int i = 0; i < COUNT; ++i) parsePattern(texts[i], &p[i]);
    for (int i = 0; i < savePlaceCount; ++i)
        parsePattern(partOneSavePlaces[i].pattern, &p[COUNT + i]);
    CallSearch calls[2] = {};
    calls[0].target = savesLookupEntry();
    calls[1].target = loaderFindFunction("Gui2::WidgetFile::LoadAnimations",
                                         loadAnimationsSignature);
    if (!findPatterns(p, COUNT + savePlaceCount, calls, 2)) {
        free(p);
        writeLog("the game's code could not be searched, so %s does nothing",
                 modTitle);
        return;
    }

    const uint64_t populate = onlyPlace(&p[POPULATE]);
    const uint64_t checkpoint = populate
        ? ripTarget(populate + AGAIN_PART_ONE_POPULATE_CHECKPOINT, 3, 7) : 0;
    if (inData(checkpoint)
        && ripTarget(populate + AGAIN_PART_ONE_POPULATE_GAMEPLAY, 3, 7)
               == checkpoint + AGAIN_CHECKPOINT_GAMEPLAY)
        global_gameSaveAt = checkpoint;
    installSaves(p + COUNT, &calls[0]);
    global_selectStories = partOneSelectStories;

    const uint64_t chapters = onlyPlace(&p[GIVE_CHAPTERS]);
    const uint64_t encounters = onlyPlace(&p[GIVE_ENCOUNTERS]);
    const uint64_t giveChapters = chapters
        ? ripTarget(chapters + AGAIN_PART_ONE_GIVE_ALL_CHAPTERS, 3, 7) : 0;
    const uint64_t giveEncounters = encounters
        ? ripTarget(encounters + AGAIN_PART_ONE_GIVE_ENCOUNTERS, 3, 7) : 0;
    if (inData(giveChapters) && inData(giveEncounters)
        && ripTarget(encounters + AGAIN_PART_ONE_GIVE_CHAPTERS, 3, 7) == giveChapters) {
        global_giveAllChaptersAt = giveChapters;
        global_giveAllEncountersAt = giveEncounters;
        gameTick(nullptr, nullptr);
        if (!loaderHookFunction("ScriptManager::ListenerUpdate",
                                listenerUpdateSignature, gameTick, nullptr))
            writeLog("the loader refused the hook on "
                     "ScriptManager::ListenerUpdate, so the game's switches for "
                     "every chapter and encounter were set once, at the start");
    } else {
        writeLog("the developer switches Give All Chapters and Give All "
                 "Encounters were not found as expected, so chapter, encounter "
                 "and cinematic select offer what the save held has reached");
    }

    char missed[512];
    missed[0] = 0;
    ConversionSites s = {};
    s.rowRegister = LOADER_REGISTER_R14;
    s.nodeRegister = LOADER_REGISTER_RBX;
    s.startCallback = loadingLeft;
    const uint64_t choiceAt = onlyPlace(&p[CHOICE]);
    s.choice = placeBefore(&p[CHOICE], AGAIN_PART_ONE_CHOICE_BACK);
    const uint64_t way = choiceAt ? ripTarget(choiceAt + AGAIN_PART_ONE_CHAPTER_WAY, 2, 6)
                                  : 0;
    if (!siteUsable(s.choice, modeReadCode, AGAIN_MODE_READ_BYTES))
        addToList(missed, sizeof(missed), "the choice of an entry");
    if (codeMatches(way, partOneChapterWayPattern)
        && siteUsable(way + AGAIN_PART_ONE_INDEXED, partOneIndexedCode, 5))
        s.indexed = way + AGAIN_PART_ONE_INDEXED;
    else
        addToList(missed, sizeof(missed), "the chapter's way of the choice");
    const uint64_t step = onlyPlace(&p[STEP_EIGHT]);
    s.stepEight = step ? step + AGAIN_PART_ONE_STEP_EIGHT_READ : 0;
    s.stepEightWay = step ? step + AGAIN_PART_ONE_STEP_EIGHT_WAY : 0;
    if (!siteUsable(s.stepEight, modeReadCode, AGAIN_MODE_READ_BYTES)
        || !siteUsable(s.stepEightWay, partOneStepEightWayCode, 7))
        addToList(missed, sizeof(missed), "step 8 of the new-game steps");
    const uint64_t create = onlyPlace(&p[CREATE]);
    s.create = create ? create + AGAIN_PART_ONE_CREATE_SITE : 0;
    if (!siteUsable(s.create, partOneCreateCode, 8))
        addToList(missed, sizeof(missed), "chapter select's creation of its save");
    const uint64_t start = onlyPlace(&p[START]);
    s.start = placeBefore(&p[START], AGAIN_PART_ONE_START_BACK);
    unsigned flag = 0;
    if (!siteUsable(s.start, partOneStartStateCode, 6)
        || !readGameBytes(start + AGAIN_PART_ONE_START_FLAG, &flag, sizeof(flag))
        || flag > 0x100000)
        addToList(missed, sizeof(missed), "the start state of a new save");
    global_startFlagAt = flag;
    global_modeAt = start ? ripTarget(start + AGAIN_PART_ONE_START_MODE, 2, 6) : 0;
    const uint64_t modeSites[] = { s.choice, s.stepEight };
    if (!inData(global_modeAt) || !sameModePlace(global_modeAt, modeSites, 2))
        addToList(missed, sizeof(missed), "the area page's mode");
    const uint64_t list = onlyPlace(&p[MODE_LIST]);
    global_modeList = (ModeListGetter)callTarget(list ? list + AGAIN_PART_ONE_MODE_LIST_CALL : 0);
    global_dataSource = (DataSourceGetter)callTarget(choiceAt ? choiceAt + AGAIN_PART_ONE_SOURCE_CALL : 0);
    global_rowIndex = (RowIndexGetter)callTarget(choiceAt ? choiceAt + AGAIN_PART_ONE_ROW_CALL : 0);
    const uint64_t story = onlyPlace(&p[STORY_NOW]);
    global_storyNowAt = story ? ripTarget(story, 2, 6) : 0;
    const uint64_t ordered = onlyPlace(&p[ORDERED]);
    global_orderedList = (OrderedListGetter)ordered;
    if (!ordered || !readGameBytes(ordered + AGAIN_ORDERED_STRIDE, &global_orderedStride,
                                    sizeof(global_orderedStride))
        || global_orderedStride <= AGAIN_ORDER_NODES || global_orderedStride > 0x100000)
        global_orderedList = nullptr;
    if (!global_modeList || !global_dataSource || !global_rowIndex
        || !inData(global_storyNowAt) || !inData(global_leftBehindValueAt)
        || !global_orderedList)
        addToList(missed, sizeof(missed), "the story's lists");
    const uint64_t loadoutByte = populate
        ? ripTarget(populate + AGAIN_PART_ONE_POPULATE_READ, 3, 7) : 0;
    uint64_t loadout = 0;
    if (inData(loadoutByte)
        && ripTarget(populate + AGAIN_PART_ONE_POPULATE_CLEAR, 2, 6) == loadoutByte
        && readGameBytes(populate + AGAIN_PART_ONE_POPULATE_NODE, &global_populateNodeAt,
                         sizeof(global_populateNodeAt))
        && global_populateNodeAt < 0x100000
        && siteUsable(populate + AGAIN_PART_ONE_LOADOUT_SITE, partOneLoadoutCode, 6))
        loadout = populate + AGAIN_PART_ONE_LOADOUT_SITE;
    global_populatePlayerRegister = LOADER_REGISTER_RSI;
    global_populateByteRegister = LOADER_REGISTER_R14;
    global_populateContinueRegister = LOADER_REGISTER_R13;
    const uint64_t built = onlyPlace(&p[BUILDER]);
    global_playerCharacter = (CharacterGetter)checkedCall(
        populate, AGAIN_PART_ONE_CHARACTER_CODE, partOneCharacterCode,
        AGAIN_PART_ONE_CHARACTER_CALL);
    global_inventorySet = (InventorySetGetter)callTarget(
        built ? built + AGAIN_PART_ONE_SET_CALL : 0);
    global_resolveLoadout = (LoadoutResolver)checkedCall(
        built, AGAIN_PART_ONE_RESOLVE_CODE, resolveCode, AGAIN_PART_ONE_RESOLVE_CALL);
    uint64_t builder = 0;
    if (global_playerCharacter && global_inventorySet && global_resolveLoadout
        && siteUsable(built + AGAIN_PART_ONE_BUILDER_SITE, partOneBuilderCode, 6))
        builder = built + AGAIN_PART_ONE_BUILDER_SITE;
    global_builderContinueRegister = LOADER_REGISTER_R15;
    global_builderContinueAt = AGAIN_HELD_IN_REGISTER;
    const uint64_t selection = populate
        ? ripTarget(populate + AGAIN_PART_ONE_POPULATE_MODE, 2, 7) : 0;
    global_selectionModeAt = inData(selection) ? selection : 0;
    SnapshotSites snapshots = {};
    char snapshotsMissed[512];
    findPartOneSnapshots(&p[COMMIT_END], &p[TASK_START_COMMIT], &p[CREATE_JOIN],
                         siteUsable(s.create, partOneCreateCode, 8) ? s.create : 0,
                         &snapshots, snapshotsMissed, sizeof(snapshotsMissed));
    UpgradeFixSites fix = {};
    char fixMissed[512];
    findPartOneUpgradeFix(&p[RECORD_RESET], populate, built,
                          siteUsable(s.create, partOneCreateCode, 8) ? s.create : 0, &fix,
                          fixMissed, sizeof(fixMissed));
    CarrySites carry = {};
    char carryMissed[512];
    findPartOneCarry(&p[TRIM_CALL], siteUsable(s.create, partOneCreateCode, 8) ? s.create : 0,
                     snapshots.write, populate, &fix, &carry, carryMissed, sizeof(carryMissed));
    RecordDropSites drop = {};
    char dropMissed[512];
    findPartOneRecordDrop(&p[CREATE_JOIN], &p[recordsEmpty], &drop, dropMissed,
                          sizeof(dropMissed));
    installPartOneRow(&p[rowHidden], &p[pagePush], &p[rowTexts], &p[rowRange],
                      &p[componentUpdate], &p[boxFlag], &calls[1]);
    free(p);

    char why[160];
    why[0] = 0;
    int loadoutPlaced = 0;
    if (missed[0])
        writeLog("encounter and cinematic select run as the game has them, not "
                 "going on with the story, since %s were not found as expected",
                 missed);
    else if (!hookConversion(&s, why, sizeof(why)))
        writeLog("encounter and cinematic select run as the game has them, not "
                 "going on with the story, since %s", why);
    else
        loadoutPlaced = hookLoadout(loadout, builder);
    if (loadoutPlaced) installUpgradeFix(&fix, fixMissed);
    installRecordDrop(&drop, dropMissed);
    installSnapshots(&snapshots, snapshotsMissed);
    installCarry(&carry, carryMissed);
}

static void installPartTwo(void) {
    const char* texts[] = {
        partTwoChoicePattern, partTwoChapterWayPattern, partTwoStepEightPattern,
        partTwoCreatePattern, partTwoRestorePattern, partTwoSaveEndPattern,
        partTwoOfferedPattern, partTwoOrderedPattern, partTwoChaptersPattern,
        partTwoPlacePattern, partTwoAreaPattern, partTwoPopulatePattern,
        partTwoBuilderPattern, partTwoEncounterQuestionPattern,
        partTwoCinematicQuestionPattern, partTwoStartScriptPattern,
        partTwoRestartPattern, partTwoCommitPattern, partTwoEncounterRestartPattern,
        partTwoCommitEndPattern, partTwoCheckpointPartsPattern, partTwoCopyEndPattern,
        partTwoUpgradeGatePattern, partTwoSlotOneCommitCallPattern,
        partTwoSlotZeroCommitCallPattern, partTwoRequestCommitCallPattern,
        partTwoRecordResetPattern, partTwoNewGamePlusResetPattern, partTwoChapterTaskPattern,
    };
    enum { CHOICE, CHAPTER_WAY, STEP_EIGHT, CREATE, RESTORE, SAVE_END, OFFERED,
           ORDERED, CHAPTERS, PLACE, AREA, POPULATE, BUILDER, ENCOUNTER_QUESTION,
           CINEMATIC_QUESTION, START_SCRIPT, RESTART, COMMIT, ENCOUNTER_RESTART,
           COMMIT_END, CHECKPOINT_PARTS, COPY_END, UPGRADE_GATE, SLOT_ONE_CALL,
           SLOT_ZERO_CALL, REQUEST_CALL, RECORD_RESET, NEW_GAME_PLUS_RESET, CHAPTER_TASK,
           COUNT };
    const int total = COUNT + savePlaceCount + classicPatternCount;
    ParsedPattern* p = (ParsedPattern*)calloc(total, sizeof(ParsedPattern));
    if (!p) {
        writeLog("there was no memory to search the game's code, so %s does "
                 "nothing", modTitle);
        return;
    }
    const ParsedPattern* const places = p + COUNT;
    const ParsedPattern* const classic = p + COUNT + savePlaceCount;
    for (int i = 0; i < COUNT; ++i) parsePattern(texts[i], &p[i]);
    for (int i = 0; i < savePlaceCount; ++i)
        parsePattern(partTwoSavePlaces[i].pattern, &p[COUNT + i]);
    for (int i = 0; i < classicPatternCount; ++i)
        parsePattern(classicPatternText[i], &p[COUNT + savePlaceCount + i]);
    CallSearch calls[2] = {};
    calls[0].target = savesLookupEntry();
    calls[1].target = loaderFindFunction("Gui2::WidgetFile::LoadAnimations",
                                         loadAnimationsSignature);
    if (!findPatterns(p, total, calls, 2)) {
        free(p);
        writeLog("the game's code could not be searched, so %s does nothing",
                 modTitle);
        return;
    }

    const uint64_t restore = onlyPlace(&p[RESTORE]);
    if (restore) global_checkpointAt = ripTarget(restore, 3, 7);
    if (inData(global_checkpointAt))
        global_gameSaveAt = global_checkpointAt - AGAIN_CHECKPOINT_GAMEPLAY;
    const uint64_t end = onlyPlace(&p[SAVE_END]);
    global_modeAt = end ? ripTarget(end + AGAIN_PART_TWO_SAVE_END_MODE, 2, 6) : 0;
    const uint64_t infoCall = onlyPlace(&classic[classicGameInfo]);
    const uint64_t infoTable = gameInfoTableOf(infoCall
                                               ? ripTarget(infoCall + gameInfoCallAt, 0, 4) : 0);
    if (inData(infoTable)) global_gameInfoAt = infoTable;
    global_savedataTextAt = savedataTextOf(onlyPlace(&places[savePlaceSavedata]));

    installSaves(places, &calls[0]);
    global_selectStories = partTwoSelectStories;
    installClassic(classic, places, restore, &calls[1]);

    const uint64_t chapters = placeBefore(&p[CHAPTERS], AGAIN_PART_TWO_CHAPTERS_BACK);
    const uint64_t placed = onlyPlace(&p[PLACE]);
    const uint64_t place = placed ? placed + AGAIN_PART_TWO_PLACE_SITE : 0;
    const uint64_t area = placeBefore(&p[AREA], AGAIN_PART_TWO_AREA_BACK);
    if (!siteUsable(chapters, partTwoChaptersCode, 5)
        || !siteUsable(place, partTwoPlaceCode, 6)
        || !siteUsable(area, partTwoAreaCode, 5))
        writeLog("chapter, encounter and cinematic select's tests were not found "
                 "as expected, so they offer what the save held has reached");
    else if (!loaderHookAddress("IWouldDoItAllOverAgain_ChaptersAsked", chapters,
                                chaptersAsked, nullptr)
             || !loaderHookAddress("IWouldDoItAllOverAgain_SavePlaced", place,
                                   savePlaced, nullptr)
             || !loaderHookAddress("IWouldDoItAllOverAgain_AreaEntriesAsked", area,
                                   areaEntriesAsked, nullptr))
        writeLog("the loader refused a hook on chapter, encounter and cinematic "
                 "select's tests, so some of them offer only what the save held "
                 "has reached");

    char missed[512];
    missed[0] = 0;
    ConversionSites s = {};
    s.rowRegister = LOADER_REGISTER_RBX;
    s.nodeRegister = LOADER_REGISTER_RDI;
    s.startCallback = saveEndStarting;
    const uint64_t choiceAt = onlyPlace(&p[CHOICE]);
    s.choice = placeBefore(&p[CHOICE], AGAIN_PART_TWO_CHOICE_BACK);
    if (!siteUsable(s.choice, modeReadCode, AGAIN_MODE_READ_BYTES))
        addToList(missed, sizeof(missed), "the choice of an entry");
    const uint64_t way = onlyPlace(&p[CHAPTER_WAY]);
    if (way && choiceAt && way > choiceAt
        && way - choiceAt < AGAIN_PART_TWO_CHAPTER_WAY_MOST
        && siteUsable(way + AGAIN_PART_TWO_INDEXED, partTwoIndexedCode, 7))
        s.indexed = way + AGAIN_PART_TWO_INDEXED;
    else
        addToList(missed, sizeof(missed), "the chapter's way of the choice");
    const uint64_t step = onlyPlace(&p[STEP_EIGHT]);
    s.stepEight = placeBefore(&p[STEP_EIGHT], AGAIN_PART_TWO_STEP_EIGHT_BACK);
    unsigned char jump = 0;
    if (step && readGameBytes(step + AGAIN_PART_TWO_STEP_EIGHT_JUMP + 1, &jump, 1))
        s.stepEightWay = step + AGAIN_PART_TWO_STEP_EIGHT_JUMP + 2
                       + (uint64_t)(int64_t)(int8_t)jump;
    if (!siteUsable(s.stepEight, modeReadCode, AGAIN_MODE_READ_BYTES)
        || !siteUsable(s.stepEightWay, partTwoStepEightWayCode, 7))
        addToList(missed, sizeof(missed), "step 8 of the new-game steps");
    const uint64_t create = onlyPlace(&p[CREATE]);
    s.create = create ? create + AGAIN_PART_TWO_CREATE_SITE : 0;
    if (!siteUsable(s.create, partTwoCreateCode, 8))
        addToList(missed, sizeof(missed), "chapter select's creation of its save");
    unsigned first = 0, second = 0;
    if (restore) s.restore = restore + AGAIN_PART_TWO_RESTORE_SITE;
    const int restoreFound = restore && inData(global_checkpointAt)
        && ripTarget(restore + AGAIN_PART_TWO_SECOND_CLEAR, 3, 7) == global_checkpointAt
        && readGameBytes(restore + AGAIN_PART_TWO_FIRST_START_POINT, &first, sizeof(first))
        && readGameBytes(restore + AGAIN_PART_TWO_SECOND_START_POINT, &second,
                         sizeof(second))
        && first < second && second <= 0x100000
        && siteUsable(s.restore, partTwoRestoreCode, 11);
    if (!restoreFound)
        addToList(missed, sizeof(missed), "the creation's restore point");
    global_startPointCopyAt[0] = first;
    global_startPointCopyAt[1] = second;
    s.start = placeBefore(&p[SAVE_END], AGAIN_PART_TWO_SAVE_END_BACK);
    if (!siteUsable(s.start, partTwoSaveEndCode, 6))
        addToList(missed, sizeof(missed), "the start of a new save");
    const uint64_t modeSites[] = { s.choice, s.stepEight };
    if (!inData(global_modeAt) || !sameModePlace(global_modeAt, modeSites, 2))
        addToList(missed, sizeof(missed), "the area page's mode");
    global_modeList = (ModeListGetter)callTarget(choiceAt ? choiceAt + AGAIN_PART_TWO_MODE_LIST_CALL : 0);
    global_dataSource = (DataSourceGetter)callTarget(choiceAt ? choiceAt + AGAIN_PART_TWO_SOURCE_CALL : 0);
    global_rowIndex = (RowIndexGetter)callTarget(choiceAt ? choiceAt + AGAIN_PART_TWO_ROW_CALL : 0);
    const uint64_t offered = onlyPlace(&p[OFFERED]);
    const uint64_t storyGetter = callTarget(offered ? offered + AGAIN_PART_TWO_STORY_CALL : 0);
    global_storyNowAt = codeMatches(storyGetter, partTwoStoryNowCode)
                      ? ripTarget(storyGetter, 2, 6) : 0;
    const uint64_t ordered = onlyPlace(&p[ORDERED]);
    global_orderedList = (OrderedListGetter)ordered;
    if (!ordered || !readGameBytes(ordered + AGAIN_ORDERED_STRIDE, &global_orderedStride,
                                    sizeof(global_orderedStride))
        || global_orderedStride <= AGAIN_ORDER_NODES || global_orderedStride > 0x100000)
        global_orderedList = nullptr;
    if (!global_modeList || !global_dataSource || !global_rowIndex
        || !inData(global_storyNowAt) || !global_orderedList)
        addToList(missed, sizeof(missed), "the story's lists");
    const uint64_t populate = onlyPlace(&p[POPULATE]);
    const uint64_t loadoutByte = populate
        ? ripTarget(populate + AGAIN_PART_TWO_POPULATE_READ, 3, 7) : 0;
    uint64_t loadout = 0;
    if (inData(loadoutByte)
        && ripTarget(populate + AGAIN_PART_TWO_POPULATE_CLEAR, 2, 7) == loadoutByte
        && readGameBytes(populate + AGAIN_PART_TWO_POPULATE_NODE, &global_populateNodeAt,
                         sizeof(global_populateNodeAt))
        && global_populateNodeAt < 0x100000
        && siteUsable(populate + AGAIN_PART_TWO_LOADOUT_SITE, partTwoLoadoutCode, 9))
        loadout = populate + AGAIN_PART_TWO_LOADOUT_SITE;
    global_populatePlayerRegister = LOADER_REGISTER_R14;
    global_populateByteRegister = LOADER_REGISTER_RBX;
    global_populateContinueRegister = LOADER_REGISTER_R12;
    const uint64_t built = onlyPlace(&p[BUILDER]);
    global_playerCharacter = (CharacterGetter)checkedCall(
        populate, AGAIN_PART_TWO_CHARACTER_CODE, partTwoCharacterCode,
        AGAIN_PART_TWO_CHARACTER_CALL);
    global_inventorySet = (InventorySetGetter)callTarget(
        built ? built + AGAIN_PART_TWO_SET_CALL : 0);
    global_resolveLoadout = (LoadoutResolver)checkedCall(
        built, AGAIN_PART_TWO_RESOLVE_CODE, resolveCode, AGAIN_PART_TWO_RESOLVE_CALL);
    uint64_t builder = 0;
    if (global_playerCharacter && global_inventorySet && global_resolveLoadout
        && siteUsable(built + AGAIN_PART_TWO_BUILDER_SITE, partTwoBuilderCode, 7))
        builder = built + AGAIN_PART_TWO_BUILDER_SITE;
    global_builderContinueRegister = LOADER_REGISTER_RBP;
    global_builderContinueAt = AGAIN_PART_TWO_BUILDER_CONTINUE;
    StartAnswerSites answers = {};
    answers.questions = findQuestions(&p[ENCOUNTER_QUESTION], &p[CINEMATIC_QUESTION]);
    const uint64_t script = onlyPlace(&p[START_SCRIPT]);
    if (script
        && callTarget(script + AGAIN_PART_TWO_START_SCRIPT_CALL)
        && siteUsable(script + AGAIN_PART_TWO_START_SCRIPT_BEFORE,
                      partTwoStartScriptBeforeCode, 7)
        && siteUsable(script + AGAIN_PART_TWO_START_SCRIPT_AFTER,
                      partTwoStartScriptAfterCode, 5)
        && ripTarget(script + AGAIN_PART_TWO_START_SCRIPT_SKIP, 2, 6)
               == ripTarget(script + AGAIN_PART_TWO_START_SCRIPT_AFTER, 1, 5)) {
        answers.before = script + AGAIN_PART_TWO_START_SCRIPT_BEFORE;
        answers.after = script + AGAIN_PART_TWO_START_SCRIPT_AFTER;
    }
    answers.restart = placeBefore(&p[RESTART], AGAIN_PART_TWO_RESTART_BACK);
    if (!siteUsable(answers.restart, partTwoRestartCode, 5)) answers.restart = 0;
    answers.commit = placeBefore(&p[COMMIT], AGAIN_PART_TWO_COMMIT_BACK);
    if (!siteUsable(answers.commit, partTwoCommitCode, 5)) answers.commit = 0;
    answers.encounterRestart = placeBefore(&p[ENCOUNTER_RESTART],
                                           AGAIN_PART_TWO_ENCOUNTER_RESTART_BACK);
    if (!siteUsable(answers.encounterRestart, partTwoEncounterRestartCode, 5))
        answers.encounterRestart = 0;
    const uint64_t gate = onlyPlace(&p[UPGRADE_GATE]);
    const uint64_t asked = answers.questions
        ? ripTarget((uint64_t)global_questionCode[AGAIN_QUESTION_ENCOUNTER] + AGAIN_QUESTION_MODE_READ,
                    2, 7)
        : 0;
    const uint64_t tested = gate ? ripTarget(gate + AGAIN_PART_TWO_GATE_TEST, 2, 7) : 0;
    const uint64_t selection = asked ? asked : tested;
    global_selectionModeAt = inData(selection) ? selection : 0;
    SnapshotSites snapshots = {};
    char snapshotsMissed[512];
    const ParsedPattern* const commitCalls[AGAIN_COMMIT_RETURNS_MOST] = {
        &p[SLOT_ONE_CALL], &p[SLOT_ZERO_CALL], &p[REQUEST_CALL],
    };
    findPartTwoSnapshots(&p[COMMIT_END], &p[CHECKPOINT_PARTS], &p[COPY_END], commitCalls,
                         placeBefore(&p[COMMIT], AGAIN_PART_TWO_COMMIT_BACK),
                         siteUsable(s.create, partTwoCreateCode, 8) ? s.create : 0,
                         restoreFound ? s.restore : 0, &snapshots, snapshotsMissed,
                         sizeof(snapshotsMissed));
    UpgradeFixSites fix = {};
    char fixMissed[512];
    findPartTwoUpgradeFix(&p[UPGRADE_GATE], &p[RECORD_RESET], built, asked,
                          restoreFound ? global_checkpointAt : 0,
                          siteUsable(s.create, partTwoCreateCode, 8) ? s.create : 0, &fix,
                          fixMissed, sizeof(fixMissed));
    CarrySites carry = {};
    char carryMissed[512];
    findPartTwoCarry(siteUsable(s.create, partTwoCreateCode, 8) ? s.create : 0,
                     restoreFound ? restore : 0, restoreFound ? s.restore : 0, populate,
                     restoreFound ? global_checkpointAt : 0, &p[NEW_GAME_PLUS_RESET], &fix,
                     &carry, carryMissed, sizeof(carryMissed));
    const uint64_t chapterTask = onlyPlace(&p[CHAPTER_TASK]);
    const uint64_t startRecordId = chapterTask
        ? callTarget(chapterTask + AGAIN_PART_TWO_CHAPTER_TASK_CALL) : 0;
    free(p);

    char why[160];
    why[0] = 0;
    if (missed[0])
        writeLog("encounter and cinematic select run as the game has them, not "
                 "going on with the story, since %s were not found as expected",
                 missed);
    else if (!hookConversion(&s, why, sizeof(why)))
        writeLog("encounter and cinematic select run as the game has them, not "
                 "going on with the story, since %s", why);
    else {
        if (hookLoadout(loadout, builder)) {
            if (global_cinematicLoadouts)
                installUpgradeFix(&fix, fixMissed);
            else
                writeLog("encounters chosen without a kept checkpoint start with their "
                         "chapter's weapon upgrades and skills, not those the game's own "
                         "Encounter Select gives, since the game's building of the player's "
                         "inventory is not hooked");
        }
        hookStartAnswers(&answers);
    }
    installSnapshots(&snapshots, snapshotsMissed);
    installCarry(&carry, carryMissed);
    installUnplayedSets(&fix, startRecordId);
}


extern "C" TLOU_PLUGIN_EXPORT const char* PluginName(void) { return "I Would Do It All Over Again"; }
extern "C" TLOU_PLUGIN_EXPORT const char* PluginVersion(void) { return "v1.0.0"; }
extern "C" TLOU_PLUGIN_EXPORT const char* PluginAuthor(void)  { return "mwith77"; }

extern "C" TLOU_PLUGIN_EXPORT int SupportsGame(LoaderHandle) { return 1; }

static volatile LONG global_initCalled = 0;

static DWORD WINAPI standalone(LPVOID) {
    Sleep(2000);
    if (!global_initCalled)
        writeLog("no loader present; nothing can be hooked");
    return 0;
}

static void pathsFrom(const char* modFolder) {
    formatInto(global_logPath, sizeof(global_logPath), "%s\\%s.log",
               modFolder, modBaseName);
    formatInto(global_iniPath, sizeof(global_iniPath), "%s\\%s.ini",
               modFolder, modBaseName);
    formatInto(global_newGamePlusPath, sizeof(global_newGamePlusPath), "%s\\%s", modFolder,
               newGamePlusFileName);
    if (!MultiByteToWideChar(CP_ACP, 0, modFolder, -1, global_modFolderPath, MAX_PATH))
        global_modFolderPath[0] = 0;
}

extern "C" TLOU_PLUGIN_EXPORT int Init(LoaderHandle loader) {
    InterlockedExchange(&global_initCalled, 1);
    if (!loaderBind(loader)) return 0;
    loaderWatchBadArguments(PluginName());
    global_originalBytes = (OriginalBytesReader)(void*)GetProcAddress(
        (HMODULE)loader, "LoaderOriginalBytes");

    const char* folder = loaderModFolder();
    if (folder && *folder) pathsFrom(folder);

    writeDefaultSettings((HMODULE)&__ImageBase, global_iniPath);
    iniWrittenAt(&global_iniReadAt);
    readSettings();

    global_moduleBase = loaderGameModuleBase();
    global_moduleSize = loaderGameModuleSize();
    global_textBase = loaderGameTextBase();
    global_textSize = loaderGameTextSize();
    if (!global_moduleBase || !global_textSize) {
        writeLog("the loader did not give the game's place in memory, so %s "
                 "does nothing", modTitle);
        return 0;
    }
    global_gameCompleteId = idOfName(gameCompleteName);
    global_defaultStartPointId = idOfName(defaultStartPointName);
    for (int n = 0; n < AGAIN_CARRIED_NAMES; ++n) keepAtStart(idOfName(carriedItemName[n]));
    global_game = gameOfProcess();
    if (global_game == AGAIN_GAME_PART_ONE || global_game == AGAIN_GAME_PART_TWO) {
        const int one = global_game == AGAIN_GAME_PART_ONE;
        global_newGamePlusLayout = one ? &partOneNewGamePlusLayout : &partTwoNewGamePlusLayout;
        global_classicSites.parseData = loaderFindFunction("jdom::ParseData",
                                                           parseDataSignature);
        if (one) installPartOne();
        else installPartTwo();
    } else {
        const char* exe = loaderGameExeName();
        const uint32_t stamp = loaderGameTimeDateStamp();
        char game[96], built[48];
        if (!exe || !exe[0] || !formatInto(game, sizeof(game), "the game, %s,",
                                           exe))
            formatInto(game, sizeof(game), "the game");
        if (stamp) writeStampDate(built, sizeof(built), stamp);
        else formatInto(built, sizeof(built), "a date the loader does not give");
        writeLog("%s is neither The Last of Us Part I nor The Last of Us Part "
                 "II (it was built on %s), so %s does nothing", game, built,
                 modTitle);
    }
    return 1;
}

BOOL APIENTRY DllMain(HMODULE self, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(self);

    char folder[MAX_PATH];
    const DWORD length = GetModuleFileNameA(self, folder, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return TRUE;
    char* slash = strrchr(folder, '\\');
    if (slash) *slash = 0;
    pathsFrom(folder);

    CloseHandle(CreateThread(nullptr, 0, standalone, nullptr, 0, nullptr));
    return TRUE;
}
