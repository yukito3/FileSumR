#pragma once

#include "model.h"

#include <cstddef>

// Minimal declarations for the NT native file API exported by ntdll.dll. They use
// private type names so they cannot clash with <winternl.h>.

struct NtUnicodeString {
    USHORT Length;         // bytes
    USHORT MaximumLength;  // bytes
    PWSTR  Buffer;
};

struct NtObjectAttributes {
    ULONG            Length;
    HANDLE           RootDirectory;
    NtUnicodeString* ObjectName;
    ULONG            Attributes;
    PVOID            SecurityDescriptor;
    PVOID            SecurityQualityOfService;
};

struct NtIoStatusBlock {
    union {
        LONG  Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
};

struct NtFileFullDirInformation {
    ULONG         NextEntryOffset;
    ULONG         FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    ULONG         FileAttributes;
    ULONG         FileNameLength;  // bytes
    ULONG         EaSize;          // holds the reparse tag for reparse points
    WCHAR         FileName[1];
};
static_assert(offsetof(NtFileFullDirInformation, FileName) == 68, "unexpected layout");

constexpr ULONG NT_FILE_FULL_DIRECTORY_INFORMATION = 2;

constexpr ULONG NT_OBJ_CASE_INSENSITIVE = 0x00000040;

constexpr ULONG NT_FILE_DIRECTORY_FILE            = 0x00000001;
constexpr ULONG NT_FILE_SYNCHRONOUS_IO_NONALERT   = 0x00000020;
constexpr ULONG NT_FILE_OPEN_FOR_BACKUP_INTENT    = 0x00004000;
constexpr ULONG NT_FILE_OPEN_REPARSE_POINT        = 0x00200000;

constexpr LONG NT_STATUS_NO_MORE_FILES = static_cast<LONG>(0x80000006u);
constexpr LONG NT_STATUS_NO_SUCH_FILE  = static_cast<LONG>(0xC000000Fu);

// Reparse tags with this bit set stand in for another name (junctions, symlinks).
constexpr ULONG NT_REPARSE_NAME_SURROGATE = 0x20000000;

extern "C" {

__declspec(dllimport) LONG __stdcall NtOpenFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess, NtObjectAttributes* ObjectAttributes,
    NtIoStatusBlock* IoStatusBlock, ULONG ShareAccess, ULONG OpenOptions);

__declspec(dllimport) LONG __stdcall NtQueryDirectoryFile(
    HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
    NtIoStatusBlock* IoStatusBlock, PVOID FileInformation, ULONG Length,
    ULONG FileInformationClass, BOOLEAN ReturnSingleEntry, NtUnicodeString* FileName,
    BOOLEAN RestartScan);

__declspec(dllimport) LONG __stdcall NtClose(HANDLE Handle);

}
