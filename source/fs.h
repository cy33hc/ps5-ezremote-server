#ifndef LAUNCHER_FS_H
#define LAUNCHER_FS_H

#pragma once
#include <string.h>
#include <string>
#include <vector>
#include <cstdint>

#define MAX_PATH_LENGTH 1024

namespace FS
{
    std::string GetPath(const std::string &path1, const std::string &path2);

    void MkDirs(const std::string &path, bool prev = false);

    void Rm(const std::string &file);
    void RmDir(const std::string &path);
    int RmRecursive(const std::string &path);

    int64_t GetSize(const std::string &path);

    bool FileExists(const std::string &path);
    bool FolderExists(const std::string &path);
    int IsFolder(const std::string &path);

    void Rename(const std::string &from, const std::string &to);

    bool Copy(const std::string &from, const std::string &to);

    bool Move(const std::string &from, const std::string &to);

    // creates file (if it exists, truncates size to 0)
    FILE *Create(const std::string &path);

    // open existing file in read/write, fails if file does not exist
    FILE *OpenRW(const std::string &path);

    // open existing file in read/write without truncating, fails if the file
    // does not exist; the caller keeps the content and rewrites it in place
    FILE *OpenUpdate(const std::string &path);

    // open existing file in read/write, fails if file does not exist
    FILE *OpenRead(const std::string &path);

    // open file for writing, next write will append data to end of it
    FILE *Append(const std::string &path);

    void Close(FILE *f);

    // repositions the file offset and returns the new position, or -1 on
    // error (lseek semantics: the caller can verify the seek reached the
    // offset it asked for)
    int64_t Seek(FILE *f, uint64_t offset);
    int Read(FILE *f, void *buffer, uint32_t size);
    int Write(FILE *f, const void *buffer, uint32_t size);

    // pushes buffered writes to disk; the parallel downloader flushes after
    // every piece write and after rewriting the resume sidecar, so the
    // sidecar never claims bytes that are not on the file yet
    void Flush(FILE *f);

    // grows the file to size (zero-filling the new tail) or shrinks it
    int SetSize(const std::string &path, uint64_t size);

    std::vector<char> Load(const std::string &path);
    bool LoadText(std::vector<std::string> *lines, const std::string &path);
    bool SaveText(std::vector<std::string> *lines, const std::string &path);

    bool Save(const std::string &path, const void *data, uint32_t size);

    std::vector<std::string> ListFiles(const std::string &path);

    int hasEndSlash(const char *path);

    int Head(const std::string &path, void* buffer, uint16_t len);
}

#endif
