#ifndef PACKAGE_ARCHIVE_H
#define PACKAGE_ARCHIVE_H

#include <windows.h>

typedef struct {
    HANDLE file;
    DWORD end;
    WORD entries;
} PackageArchive;

BOOL archive_entry(PackageArchive *archive, const WCHAR *name, const WCHAR *source);
BOOL archive_finish(PackageArchive *archive);

#endif
