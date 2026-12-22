#include "archive.h"

#define ZIP_LIMIT 0x70000000UL

#pragma pack(push, 1)
typedef struct {
    DWORD signature;
    WORD version, flags, method, time, date;
    DWORD crc, compressed, uncompressed;
    WORD name_length, extra_length;
} LocalHeader;

typedef struct {
    DWORD signature;
    WORD creator;
    WORD version, flags, method, time, date;
    DWORD crc, compressed, uncompressed;
    WORD name_length, extra_length, comment_length, disk, internal_attributes;
    DWORD external_attributes, offset;
} CentralHeader;

typedef struct {
    DWORD signature;
    WORD disk, central_disk, disk_entries, entries;
    DWORD size, offset;
    WORD comment_length;
} EndRecord;
#pragma pack(pop)

C_ASSERT(sizeof(LocalHeader) == 30);
C_ASSERT(sizeof(CentralHeader) == 46);
C_ASSERT(sizeof(EndRecord) == 22);

static BYTE buffer[32768];
static DWORD crc_table[256];

static DWORD update_crc(DWORD crc, DWORD size)
{
    DWORD i, bit, value;
    if (!crc_table[1]) {
        for (i = 0; i < 256; ++i) {
            value = i;
            for (bit = 0; bit < 8; ++bit)
                value = (value >> 1) ^ ((value & 1) ? 0xedb88320UL : 0);
            crc_table[i] = value;
        }
    }
    for (i = 0; i < size; ++i)
        crc = crc_table[(crc ^ buffer[i]) & 0xff] ^ (crc >> 8);
    return crc;
}

static BOOL read_exact(HANDLE file, void *data, DWORD size)
{
    DWORD got;
    return ReadFile(file, data, size, &got, NULL) && got == size;
}

static BOOL write_exact(HANDLE file, const void *data, DWORD size)
{
    DWORD written;
    return WriteFile(file, data, size, &written, NULL) && written == size;
}

static BOOL seek(HANDLE file, DWORD offset)
{
    return SetFilePointer(file, offset, NULL, FILE_BEGIN) == offset;
}

BOOL archive_entry(PackageArchive *archive, const WCHAR *name, const WCHAR *source)
{
    LocalHeader header = {0x04034b50, 20, 0, 0, 0, 33};
    char ascii[MAX_PATH + 1];
    HANDLE input = INVALID_HANDLE_VALUE;
    DWORD length = 0, high, size = 0, left, chunk, position = archive->end;
    DWORD crc = 0xffffffffUL;
    BOOL ok = TRUE;

    while (*name) {
        if (*name < 32 || *name > 126 || length >= MAX_PATH - 1) {
            SetLastError(ERROR_INVALID_NAME);
            return FALSE;
        }
        ascii[length++] = (char)(*name == L'\\' ? '/' : *name);
        ++name;
    }
    if (!source) ascii[length++] = '/';
    if (archive->entries >= 65534) {
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    header.name_length = (WORD)length;
    if (source) {
        input = CreateFile(source, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
        if (input == INVALID_HANDLE_VALUE) return FALSE;
        size = GetFileSize(input, &high);
        if (high || size >= ZIP_LIMIT) {
            CloseHandle(input);
            SetLastError(ERROR_NOT_SUPPORTED);
            return FALSE;
        }
    }
    if (position + sizeof(header) + length + size > ZIP_LIMIT) {
        if (source) CloseHandle(input);
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    header.compressed = header.uncompressed = size;
    ok = write_exact(archive->file, &header, sizeof(header)) &&
         write_exact(archive->file, ascii, length);
    if (source) {
        for (left = size; ok && left; left -= chunk) {
            chunk = left > sizeof(buffer) ? sizeof(buffer) : left;
            ok = read_exact(input, buffer, chunk) && write_exact(archive->file, buffer, chunk);
            if (ok) crc = update_crc(crc, chunk);
        }
        CloseHandle(input);
    }
    archive->end += sizeof(header) + length + size;
    header.crc = crc ^ 0xffffffffUL;
    if (!ok || !seek(archive->file, position) ||
        !write_exact(archive->file, &header, sizeof(header)) ||
        !seek(archive->file, archive->end)) return FALSE;
    ++archive->entries;
    return TRUE;
}

BOOL archive_finish(PackageArchive *archive)
{
    LocalHeader local;
    CentralHeader central;
    EndRecord end = {0x06054b50};
    char name[MAX_PATH + 1];
    DWORD offset = 0, writing = archive->end;
    unsigned i;

    for (i = 0; i < archive->entries; ++i) {
        if (!seek(archive->file, offset) || !read_exact(archive->file, &local, sizeof(local)) ||
            local.signature != 0x04034b50 || !local.name_length ||
            local.name_length > sizeof(name) || !read_exact(archive->file, name, local.name_length))
            return FALSE;
        central.signature = 0x02014b50;
        central.creator = 20;
        central.version = local.version;
        central.flags = local.flags;
        central.method = local.method;
        central.time = local.time;
        central.date = local.date;
        central.crc = local.crc;
        central.compressed = local.compressed;
        central.uncompressed = local.uncompressed;
        central.name_length = local.name_length;
        central.extra_length = central.comment_length = central.disk = central.internal_attributes = 0;
        central.external_attributes = name[local.name_length - 1] == '/' ? FILE_ATTRIBUTE_DIRECTORY : 0;
        central.offset = offset;
        if (!seek(archive->file, writing) || !write_exact(archive->file, &central, sizeof(central)) ||
            !write_exact(archive->file, name, local.name_length)) return FALSE;
        writing += sizeof(central) + local.name_length;
        offset += sizeof(local) + local.name_length + local.compressed;
    }
    end.disk_entries = end.entries = archive->entries;
    end.size = writing - archive->end;
    end.offset = archive->end;
    return write_exact(archive->file, &end, sizeof(end)) && FlushFileBuffers(archive->file);
}
