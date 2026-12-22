#include <windows.h>
#include <string.h>
#include "archive.h"

#define MANIFEST_LIMIT 65536
#define MAX_DEPTH 16
#define REPARSE_ATTRIBUTE 0x400

static const WCHAR qt_root[] = L"\\HDD3\\Qt";
static HANDLE log_file = INVALID_HANDLE_VALUE;
static BYTE manifest_bytes[MANIFEST_LIMIT];
static WCHAR manifest_text[MANIFEST_LIMIT];

typedef struct {
    DWORD id;
    BOOL have_id, have_name;
    WCHAR exe[MAX_PATH], pane[MAX_PATH], minimized[MAX_PATH], ota[MAX_PATH];
} Manifest;

typedef struct {
    ULONGLONG bytes;
    DWORD files, directories, skipped;
} Inventory;

static void log_line(const WCHAR *text)
{
    DWORD written;
    WriteFile(log_file, text, (DWORD)wcslen(text) * sizeof(WCHAR), &written, NULL);
    WriteFile(log_file, L"\r\n", 4, &written, NULL);
    FlushFileBuffers(log_file);
}

static BOOL io_error(const WCHAR *operation, const WCHAR *path)
{
    DWORD error = GetLastError();
    WCHAR message[96];
    wsprintf(message, L"%s failed, Win32 error 0x%08lX", operation, error);
    log_line(message);
    log_line(path);
    return FALSE;
}

static BOOL space(WCHAR c)
{
    return c == L' ' || c == L'\t';
}

static int argument(const WCHAR **command, WCHAR out[MAX_PATH])
{
    const WCHAR *p = *command;
    BOOL quoted = FALSE;
    unsigned length = 0;
    while (space(*p)) ++p;
    if (!*p) return 0;
    while (*p && (quoted || !space(*p))) {
        if (*p == L'"') quoted = !quoted;
        else {
            if (length == MAX_PATH - 1) return -1;
            out[length++] = *p;
        }
        ++p;
    }
    if (quoted || !length) return -1;
    out[length] = 0;
    *command = p;
    return 1;
}

static BOOL join(WCHAR out[MAX_PATH], const WCHAR *base, const WCHAR *child)
{
    size_t a = wcslen(base), b = wcslen(child);
    if (a + 1 + b >= MAX_PATH) {
        log_line(L"Path exceeds MAX_PATH");
        log_line(base);
        log_line(child);
        return FALSE;
    }
    memcpy(out, base, a * sizeof(WCHAR));
    out[a] = L'\\';
    memcpy(out + a + 1, child, (b + 1) * sizeof(WCHAR));
    return TRUE;
}

static BOOL relative_path(WCHAR *path)
{
    WCHAR *p = path, *component = path;
    for (;; ++p) {
        WCHAR c = *p;
        if (c == L'/') c = *p = L'\\';
        if (c == 0 || c == L'\\') {
            if (p == component || p[-1] == L'.' || space(p[-1])) return FALSE;
            if (!c) return TRUE;
            component = p + 1;
        } else if (c < 32 || c == L':' || c == L'*' || c == L'?' ||
                   c == L'"' || c == L'<' || c == L'>' || c == L'|') {
            return FALSE;
        }
    }
}

static BOOL inside(const WCHAR *path, const WCHAR *root)
{
    size_t n = wcslen(root);
    WCHAR prefix[MAX_PATH];
    if (wcslen(path) < n || (path[n] && path[n] != L'\\')) return FALSE;
    memcpy(prefix, path, n * sizeof(WCHAR));
    prefix[n] = 0;
    return lstrcmpiW(prefix, root) == 0;
}

static BOOL is_file(const WCHAR *path)
{
    DWORD attributes = GetFileAttributes(path);
    return attributes != INVALID_FILE_ATTRIBUTES &&
           !(attributes & (FILE_ATTRIBUTE_DIRECTORY | REPARSE_ATTRIBUTE));
}

static BOOL parse_id(const WCHAR *value, DWORD *id)
{
    DWORD result = 0;
    unsigned i;
    if (wcslen(value) != 10 || value[0] != L'0' || (value[1] != L'x' && value[1] != L'X'))
        return FALSE;
    for (i = 2; i < 10; ++i) {
        WCHAR c = value[i];
        unsigned digit;
        if (c >= L'0' && c <= L'9') digit = c - L'0';
        else if (c >= L'a' && c <= L'f') digit = c - L'a' + 10;
        else if (c >= L'A' && c <= L'F') digit = c - L'A' + 10;
        else return FALSE;
        result = (result << 4) | digit;
    }
    if (result == 0) return FALSE;
    *id = result;
    return TRUE;
}

static BOOL read_text(const WCHAR *path)
{
    HANDLE file = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD count, size, offset = 0, i;
    int length;
    if (file == INVALID_HANDLE_VALUE) return io_error(L"Opening manifest", path);
    size = GetFileSize(file, NULL);
    if (!size || size > sizeof(manifest_bytes)) {
        CloseHandle(file);
        return FALSE;
    }
    if (!ReadFile(file, manifest_bytes, size, &count, NULL) || count != size) {
        CloseHandle(file);
        return FALSE;
    }
    CloseHandle(file);
    if (size >= 2 && manifest_bytes[0] == 0xff && manifest_bytes[1] == 0xfe) {
        if (size & 1) return FALSE;
        length = (size - 2) / sizeof(WCHAR);
        memcpy(manifest_text, manifest_bytes + 2, length * sizeof(WCHAR));
    } else {
        if (size >= 3 && manifest_bytes[0] == 0xef && manifest_bytes[1] == 0xbb &&
            manifest_bytes[2] == 0xbf) offset = 3;
        length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                     (const char *)manifest_bytes + offset, size - offset,
                                     manifest_text, _countof(manifest_text) - 1);
    }
    if (length <= 0) return FALSE;
    for (i = 0; i < (DWORD)length; ++i)
        if (!manifest_text[i]) return FALSE;
    manifest_text[length] = 0;
    return TRUE;
}

static BOOL copy_value(WCHAR target[MAX_PATH], const WCHAR *value)
{
    size_t n = wcslen(value);
    if (n >= MAX_PATH || target[0]) return FALSE;
    memcpy(target, value, (n + 1) * sizeof(WCHAR));
    return n && relative_path(target);
}

static BOOL parse_manifest(Manifest *manifest)
{
    WCHAR *line = manifest_text;
    BOOL common = FALSE;
    while (*line) {
        WCHAR *end = line, *key, *value, *tail;
        while (*end && *end != L'\n' && *end != L'\r') ++end;
        key = line;
        line = end;
        while (*line == L'\r' || *line == L'\n') ++line;
        *end = 0;
        while (space(*key)) ++key;
        if (*key == L'[') {
            tail = key + 1;
            while (*tail && *tail != L']') ++tail;
            if (*tail == L']') *tail = 0;
            common = lstrcmpiW(key + 1, L"Common") == 0;
            continue;
        }
        if (!common || !*key || *key == L';' || *key == L'#') continue;
        value = key;
        while (*value && *value != L'=') ++value;
        if (!*value) continue;
        tail = value++;
        while (tail > key && space(tail[-1])) --tail;
        *tail = 0;
        while (space(*value)) ++value;
        tail = value;
        if (*value == L'"') {
            tail = ++value;
            while (*tail && *tail != L'"') ++tail;
            if (!*tail) return FALSE;
        } else {
            while (*tail && *tail != L';') ++tail;
            while (tail > value && space(tail[-1])) --tail;
        }
        *tail = 0;
        if (lstrcmpiW(key, L"PackageID") == 0) {
            if (manifest->have_id || !parse_id(value, &manifest->id)) return FALSE;
            manifest->have_id = TRUE;
        } else if (lstrcmpiW(key, L"ApplicationName") == 0) {
            manifest->have_name = *value != 0;
        } else if (lstrcmpiW(key, L"ViewProcessName") == 0 && *value) {
            if (!copy_value(manifest->exe, value)) return FALSE;
        } else if (lstrcmpiW(key, L"IconPath") == 0 && *value) {
            if (!copy_value(manifest->pane, value)) return FALSE;
        } else if (lstrcmpiW(key, L"IconPathMinimized") == 0 && *value) {
            if (!copy_value(manifest->minimized, value)) return FALSE;
        } else if (lstrcmpiW(key, L"IconPathOTA") == 0 && *value) {
            if (!copy_value(manifest->ota, value)) return FALSE;
        }
    }
    return manifest->have_id && manifest->have_name;
}

static BOOL require_file(const WCHAR *source, const WCHAR *relative)
{
    WCHAR path[MAX_PATH];
    if (!*relative) return TRUE;
    if (!join(path, source, relative)) return FALSE;
    if (is_file(path)) return TRUE;
    log_line(L"Missing or invalid manifest asset");
    log_line(path);
    return FALSE;
}

static BOOL artifact(const WCHAR *name)
{
    size_t n = wcslen(name);
    return (n >= 4 && lstrcmpiW(name + n - 4, L".vbf") == 0) ||
           (n >= 8 && lstrcmpiW(name + n - 8, L".vbf.bak") == 0);
}

static BOOL walk(const WCHAR *source, size_t root_length, unsigned depth,
                 Inventory *inventory, PackageArchive *archive)
{
    WCHAR input[MAX_PATH], name[MAX_PATH];
    WIN32_FIND_DATA found;
    HANDLE scan;
    DWORD error = ERROR_NO_MORE_FILES;
    BOOL success = TRUE;
    if (depth > MAX_DEPTH) {
        log_line(L"Package tree exceeds 16 levels");
        return FALSE;
    }
    if (!join(input, source, L"*")) return FALSE;
    scan = FindFirstFile(input, &found);
    if (scan == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_NO_MORE_FILES ||
               io_error(L"Listing source directory", source);
    }
    do {
        size_t n = wcslen(found.cFileName);
        BOOL directory = (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (lstrcmpW(found.cFileName, L".") == 0 || lstrcmpW(found.cFileName, L"..") == 0)
            continue;
        if (!depth && !directory && artifact(found.cFileName)) {
            ++inventory->skipped;
            continue;
        }
        memcpy(name, found.cFileName, (n + 1) * sizeof(WCHAR));
        if (!relative_path(name) || (found.dwFileAttributes & REPARSE_ATTRIBUTE)) {
            log_line(L"Unsupported package entry");
            log_line(found.cFileName);
            success = FALSE;
            break;
        }
        if (!join(input, source, name)) {
            success = FALSE;
            break;
        }
        {
            const WCHAR *relative = input + root_length + 1;
            const WCHAR *c;
            for (c = relative; *c && *c >= 32 && *c <= 126; ++c) {}
            if (*c || wcslen(relative) + 32 >= MAX_PATH) {
                log_line(L"Archive path is too long or contains non-ASCII characters.");
                log_line(relative);
                success = FALSE;
                break;
            }
            if (archive && !archive_entry(archive, relative, directory ? NULL : input)) {
                success = io_error(L"Archiving package entry", input);
                break;
            }
        }
        if (directory) {
            ++inventory->directories;
            if (!walk(input, root_length, depth + 1, inventory, archive)) {
                success = FALSE;
                break;
            }
        } else {
            ++inventory->files;
            inventory->bytes += ((ULONGLONG)found.nFileSizeHigh << 32) | found.nFileSizeLow;
        }
    } while (FindNextFile(scan, &found));
    if (success) error = GetLastError();
    FindClose(scan);
    if (!success) return FALSE;
    if (error == ERROR_NO_MORE_FILES) return TRUE;
    SetLastError(error);
    return io_error(L"Enumerating source directory", source);
}

typedef void *(__cdecl *ProcessCtor)(void *, int);
typedef void *(__cdecl *ExternalCtor)(void *, int, int);
typedef void *(__cdecl *StringCtor)(void *, const WCHAR *);
typedef void (__cdecl *ObjectCall)(void *);
typedef BOOL (__cdecl *ProcessCall)(void *);
typedef DWORD (__cdecl *NotifyInstall)(DWORD, void *);

static BOOL request_install(const WCHAR *package, const WCHAR *path, BOOL dry_run)
{
    static ULONGLONG process[4], external[0x280 / 8];
    ULONGLONG install_info[2];
    WCHAR line[96];
    BOOL sent = FALSE;
    DWORD result;
    HMODULE standard = LoadLibrary(L"\\Windows\\NStandardLib.dll");
    HMODULE ipi = LoadLibrary(L"\\Windows\\IPILib.dll");
    ProcessCtor make_process;
    ProcessCall register_process, unregister_process;
    ExternalCtor make_external;
    StringCtor make_string;
    ObjectCall destroy_process, destroy_external, initialize;
    NotifyInstall notify_install;

    if (!standard || !ipi) {
        log_line(L"Native IPI DLLs unavailable.");
        goto done;
    }
    make_process = (ProcessCtor)GetProcAddress(standard, (LPCWSTR)97);
    destroy_process = (ObjectCall)GetProcAddress(standard, (LPCWSTR)217);
    register_process = (ProcessCall)GetProcAddress(standard, (LPCWSTR)973);
    unregister_process = (ProcessCall)GetProcAddress(standard, (LPCWSTR)1154);
    make_string = (StringCtor)GetProcAddress(standard, (LPCWSTR)116);
    make_external = (ExternalCtor)GetProcAddress(ipi, (LPCWSTR)643);
    destroy_external = (ObjectCall)GetProcAddress(ipi, (LPCWSTR)2027);
    initialize = (ObjectCall)GetProcAddress(ipi, (LPCWSTR)7516);
    notify_install = (NotifyInstall)GetProcAddress(ipi, (LPCWSTR)7687);
    if (!make_process || !destroy_process || !register_process || !unregister_process ||
        !make_string || !make_external || !destroy_external || !initialize || !notify_install) {
        log_line(L"Required native IPI exports unavailable.");
        goto done;
    }
    if (dry_run) {
        log_line(L"Resolved native install API. Would send install type 1 with package ID and archive");
        log_line(package);
        log_line(path);
        sent = TRUE;
        goto done;
    }
    make_process(process, 0);
    if (!register_process(process)) {
        log_line(L"Could not register package-install's own process identity.");
        destroy_process(process);
        goto done;
    }
    make_external(external, 0x8000, 0x2000);
    initialize(external);
    /* ARM CE passes the nontrivial by-value struct indirectly. The callee
       destroys both NStrings in the argument, including on send failure. */
    make_string(&install_info[0], package);
    make_string(&install_info[1], path);
    result = notify_install(1, install_info);
    wsprintf(line, L"QtArbiter NotifyInstall transport result 0x%08lX", result);
    log_line(line);
    sent = result == 0;
    destroy_external(external);
    if (!unregister_process(process)) log_line(L"Could not unregister package-install's IPI identity.");
    destroy_process(process);

done:
    if (ipi) FreeLibrary(ipi);
    if (standard) FreeLibrary(standard);
    return sent;
}

static BOOL same_file(const WCHAR *left, const WCHAR *right)
{
    static BYTE left_data[4096], right_data[4096];
    HANDLE a, b;
    DWORD a_read, b_read;
    BOOL matched = FALSE;

    a = CreateFile(left, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (a == INVALID_HANDLE_VALUE) return FALSE;
    b = CreateFile(right, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (b != INVALID_HANDLE_VALUE) {
        while (ReadFile(a, left_data, sizeof(left_data), &a_read, NULL) &&
               ReadFile(b, right_data, sizeof(right_data), &b_read, NULL) &&
               a_read == b_read && memcmp(left_data, right_data, a_read) == 0) {
            if (!a_read) {
                matched = TRUE;
                break;
            }
        }
        CloseHandle(b);
    }
    CloseHandle(a);
    return matched;
}

static BOOL observe_install(const WCHAR *archive, const WCHAR *app, const WCHAR *source,
                            const Manifest *requested, BOOL update)
{
    WCHAR manifest_path[MAX_PATH], source_manifest[MAX_PATH], source_exe[MAX_PATH], installed_exe[MAX_PATH];
    Manifest installed = {0};
    unsigned i;
    if (!join(manifest_path, app, L"ManifestFile.ini") ||
        !join(source_manifest, source, L"ManifestFile.ini") ||
        !join(source_exe, source, requested->exe) ||
        !join(installed_exe, app, requested->exe)) return FALSE;
    log_line(L"Waiting up to 120 seconds for archive cleanup and the installed manifest.");
    for (i = 0; i < 120; ++i) {
        if (GetFileAttributes(archive) == INVALID_FILE_ATTRIBUTES &&
            GetLastError() == ERROR_FILE_NOT_FOUND && is_file(manifest_path)) {
            if (read_text(manifest_path) && parse_manifest(&installed) && installed.id == requested->id &&
                require_file(app, installed.exe) && require_file(app, installed.pane) &&
                require_file(app, installed.minimized) && require_file(app, installed.ota) &&
                (!update || (same_file(source_manifest, manifest_path) &&
                             same_file(source_exe, installed_exe)))) {
                log_line(L"Observed archive cleanup and validated installed package files.");
                log_line(L"QtArbiter sends its formal completion status to OTAManager. Verify the new tile in HMI.");
                return TRUE;
            }
            if (!update) {
                log_line(L"Installed manifest or its assets did not match the expected package.");
                return FALSE;
            }
        }
        Sleep(1000);
    }
    log_line(L"Timed out observing installation. Check QtArbiter or OTAManager before retrying.");
    return FALSE;
}

static BOOL install_package(void)
{
    const WCHAR *command = GetCommandLineW();
    WCHAR source[MAX_PATH], option[MAX_PATH], path[MAX_PATH], destination[MAX_PATH];
    WCHAR package[16], archive_name[48], archive_path[MAX_PATH], app[MAX_PATH], message[128];
    WCHAR native_temp[MAX_PATH];
    WCHAR icon_source[MAX_PATH];
    static Manifest manifest;
    Inventory plan = {0}, copied = {0};
    PackageArchive archive = {INVALID_HANDLE_VALUE, 0, 0};
    ULARGE_INTEGER available, total, free_bytes;
    ULONGLONG alias_bytes = 0, required;
    DWORD attributes, error;
    int status;
    size_t length;
    BOOL dry_run = FALSE, update = FALSE, destination_exists, pane_alias = FALSE;

    if (argument(&command, source) != 1) return FALSE;
    {
        const WCHAR *name = source, *p;
        for (p = source; *p; ++p)
            if (*p == L'\\' || *p == L'/') name = p + 1;
        if (lstrcmpiW(name, L"package-install.exe") == 0 && argument(&command, source) != 1)
            return FALSE;
    }
    while ((status = argument(&command, option)) == 1) {
        if (!dry_run && lstrcmpiW(option, L"--dry-run") == 0) {
            dry_run = TRUE;
        } else if (!update && lstrcmpiW(option, L"--update") == 0) {
            update = TRUE;
        } else {
            return FALSE;
        }
    }
    if (status < 0) return FALSE;
    if (update) log_line(L"Update enabled. QtArbiter handles any existing package.");

    if (dry_run) log_line(L"Dry run. Only this log is written.");
    length = wcslen(source);
    while (length > 1 && (source[length - 1] == L'\\' || source[length - 1] == L'/'))
        source[--length] = 0;
    if (source[0] != L'\\' || !relative_path(source + 1) ||
        inside(source, qt_root) || inside(qt_root, source)) {
        log_line(L"Use an absolute source directory outside the destination tree.");
        return FALSE;
    }
    attributes = GetFileAttributes(source);
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (attributes & REPARSE_ATTRIBUTE)) {
        log_line(L"Source directory unavailable or unsupported.");
        return FALSE;
    }
    log_line(L"Source directory");
    log_line(source);
    if (!join(path, source, L"ManifestFile.ini") || !is_file(path) ||
        !read_text(path) || !parse_manifest(&manifest)) {
        log_line(L"Expected a readable ManifestFile.ini with [Common] PackageID and ApplicationName.");
        return FALSE;
    }
    if (!require_file(source, manifest.exe) || !require_file(source, manifest.minimized) ||
        !require_file(source, manifest.ota)) return FALSE;
    if (lstrcmpiW(manifest.pane, L"app_pane.png") == 0) {
        if (!join(path, source, manifest.pane) || !join(icon_source, source, L"app_icon.png"))
            return FALSE;
        pane_alias = GetFileAttributes(path) == INVALID_FILE_ATTRIBUTES && is_file(icon_source);
    }
    if (!pane_alias && !require_file(source, manifest.pane)) return FALSE;

    wsprintf(package, L"0x%08lX", manifest.id);
    wsprintf(archive_name, L".package-install-%08lX.zip", manifest.id);
    if (!join(destination, qt_root, package) || !join(archive_path, qt_root, archive_name) ||
        !join(app, destination, L"app") || !join(native_temp, L"\\HDD7\\Qt", package)) return FALSE;
    log_line(L"Package destination");
    log_line(destination);
    attributes = GetFileAttributes(qt_root);
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (attributes & REPARSE_ATTRIBUTE)) {
        log_line(L"Expected an existing HDD3 Qt application root.");
        return FALSE;
    }
    attributes = GetFileAttributes(destination);
    error = GetLastError();
    destination_exists = attributes != INVALID_FILE_ATTRIBUTES;
    if (destination_exists) {
        if (!update) {
            log_line(L"Package ID already exists. Use --update to request replacement.");
            return FALSE;
        }
        if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & REPARSE_ATTRIBUTE) ||
            !join(path, app, L"ManifestFile.ini") || !is_file(path)) {
            log_line(L"Existing destination is not a complete installed package.");
            return FALSE;
        }
    } else if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
        return io_error(L"Checking destination", destination);
    }
    if (GetFileAttributes(archive_path) != INVALID_FILE_ATTRIBUTES ||
        GetFileAttributes(native_temp) != INVALID_FILE_ATTRIBUTES) {
        log_line(L"A package archive or QtArbiter temporary directory already exists for this ID.");
        log_line(archive_path);
        log_line(native_temp);
        return FALSE;
    }
    if (!walk(source, wcslen(source), 0, &plan, NULL)) return FALSE;
    if (pane_alias) {
        WIN32_FIND_DATA found;
        HANDLE scan = FindFirstFile(icon_source, &found);
        if (scan == INVALID_HANDLE_VALUE) return io_error(L"Checking pane icon fallback", icon_source);
        FindClose(scan);
        alias_bytes = ((ULONGLONG)found.nFileSizeHigh << 32) | found.nFileSizeLow;
        log_line(L"Missing app_pane.png. Using packaged app_icon.png to supply it.");
    }
    wsprintf(message, L"Package inventory: %lu files, %lu directories, %lu VBF artifacts skipped",
             plan.files, plan.directories, plan.skipped);
    log_line(message);
    required = plan.bytes + alias_bytes + ((ULONGLONG)plan.files + plan.directories + 1) * 600;
    if (required > 0x70000000UL || (ULONGLONG)plan.files + plan.directories + 1 > 65534) {
        log_line(L"Package exceeds the classic ZIP limits of this installer.");
        return FALSE;
    }
    if (!GetDiskFreeSpaceEx(L"\\HDD3\\", &available, &total, &free_bytes))
        return io_error(L"Checking free space", L"\\HDD3\\");
    if (available.QuadPart < required * 2) {
        log_line(L"Insufficient free space on HDD3 for the archive and installed package.");
        return FALSE;
    }
    if (!GetDiskFreeSpaceEx(L"\\HDD7\\", &available, &total, &free_bytes))
        return io_error(L"Checking QtArbiter unpacking volume", L"\\HDD7\\");
    if (available.QuadPart < required) {
        log_line(L"Insufficient free space on HDD7 for QtArbiter unpacking.");
        return FALSE;
    }
    if (dry_run) {
        if (!request_install(package, archive_path, TRUE)) return FALSE;
        log_line(L"Dry run passed. No package files changed.");
        return TRUE;
    }

    archive.file = CreateFile(archive_path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (archive.file == INVALID_HANDLE_VALUE) return io_error(L"Creating ZIP archive", archive_path);
    log_line(L"Creating native install archive");
    log_line(archive_path);
    if (!walk(source, wcslen(source), 0, &copied, &archive)) goto failed;
    if (copied.files != plan.files || copied.directories != plan.directories ||
        copied.bytes != plan.bytes) {
        log_line(L"Source inventory changed during installation.");
        goto failed;
    }
    if ((pane_alias && !archive_entry(&archive, manifest.pane, icon_source)) ||
        !archive_finish(&archive)) {
        io_error(L"Finishing ZIP archive", archive_path);
        goto failed;
    }
    CloseHandle(archive.file);
    if ((GetFileAttributes(destination) != INVALID_FILE_ATTRIBUTES) != destination_exists) {
        log_line(L"The destination changed while building the archive. Install request skipped.");
        DeleteFile(archive_path);
        return FALSE;
    }
    if (!request_install(package, archive_path, FALSE)) {
        log_line(L"Install was not confirmed queued. Archive retained. Check the log before retrying.");
        return FALSE;
    }
    return observe_install(archive_path, app, source, &manifest, update);

failed:
    CloseHandle(archive.file);
    if (!DeleteFile(archive_path)) io_error(L"Removing incomplete archive", archive_path);
    return FALSE;
}

void __cdecl PackageInstallEntry(void)
{
    static const WCHAR bom = 0xfeff;
    DWORD written, wait;
    BOOL success;
    HANDLE lock = CreateMutex(NULL, FALSE, L"VolvoQtPackageInstall");
    if (!lock) ExitThread(1);
    /* ProcessLauncher can dispatch consecutive run.txt entries before the first
       package finishes. Serialize access to QtArbiter and the shared log. */
    wait = WaitForSingleObject(lock, 150000);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
        CloseHandle(lock);
        ExitThread(1);
    }
    log_file = CreateFile(L"\\UH10\\package-install.log", GENERIC_WRITE, FILE_SHARE_READ,
                          NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (log_file == INVALID_HANDLE_VALUE) {
        ReleaseMutex(lock);
        CloseHandle(lock);
        ExitThread(1);
    }
    WriteFile(log_file, &bom, sizeof(bom), &written, NULL);
    success = install_package();
    if (!success) log_line(L"Install not confirmed. Usage: package-install.exe \"\\UH10\\Package\" [--dry-run] [--update]");
    CloseHandle(log_file);
    ReleaseMutex(lock);
    CloseHandle(lock);
    ExitThread(success ? 0 : 1);
}
