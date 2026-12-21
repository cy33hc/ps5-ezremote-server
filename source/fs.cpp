#include "fs.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/time.h>
// #include <filesystem>

#include <stdio.h>
#include <unistd.h>
#include <vector>
#include <sys/stat.h>
#include "util.h"

#if defined(EZREMOTE_ENABLE_UI)
#include "windows.h"
#endif

namespace FS
{
    int hasEndSlash(const char *path)
    {
        return path[strlen(path) - 1] == '/';
    }

    void MkDirs(const std::string &ppath, bool prev)
    {
        std::string path = ppath;
        if (!prev)
        {
            path.push_back('/');
        }
        auto ptr = path.begin();
        while (true)
        {
            ptr = std::find(ptr, path.end(), '/');
            if (ptr == path.end())
                break;

            char last = *ptr;
            *ptr = 0;
            int err = mkdir(path.c_str(), 0777);
            *ptr = last;
            ++ptr;
        }
    }

    void Rm(const std::string &file)
    {
        remove(file.c_str());
    }

    void RmDir(const std::string &path)
    {
        rmdir(path.c_str());
    }

    int64_t GetSize(const std::string &path)
    {
        struct stat file_stat = {0};
        int err = stat(path.c_str(), &file_stat);
        if (err < 0)
        {
            return -1;
        }
        return file_stat.st_size;
    }

    bool FileExists(const std::string &path)
    {
        struct stat file_stat = {0};
        return (stat(path.c_str(), std::addressof(file_stat)) == 0 && S_ISREG(file_stat.st_mode));
    }

    bool FolderExists(const std::string &path)
    {
        struct stat dir_stat = {0};
        return (stat(path.c_str(), &dir_stat) == 0);
    }

    int IsFolder(const std::string &path)
    {
        struct stat dir_stat = {0};
        if (stat(path.c_str(), &dir_stat) != 0)
            return -1;
        if (S_ISDIR(dir_stat.st_mode))
            return 1;
        return 0;
    }

    void Rename(const std::string &from, const std::string &to)
    {
        int res = rename(from.c_str(), to.c_str());
    }

    int Create(const std::string &path)
    {
        // fopen "wb": write-only, create if missing, truncate.
        int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0777);

        return fd;
    }

    int OpenRW(const std::string &path)
    {
        // fopen "w+b": read/write, create if missing, truncate.
        int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0777);
        return fd;
    }

    int OpenUpdate(const std::string &path)
    {
        // No truncation: the caller keeps the existing content and grows or
        // rewrites it in place. Fails when the file does not exist.
        // fopen "r+b": read/write on an existing file, no create.
        int fd = open(path.c_str(), O_RDWR, 0777);
        return fd;
    }

    int OpenRead(const std::string &path)
    {
        // fopen "rb": read-only on an existing file, no create.
        int fd = open(path.c_str(), O_RDONLY, 0777);
        return fd;
    }

    int Append(const std::string &path)
    {
        // fopen "ab": write-only, create if missing, every write at the end.
        int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0777);
        return fd;
    }

    int64_t Seek(int fd, uint64_t offset)
    {
        // lseek semantics: return the new position so the caller can verify
        // the seek reached the offset it asked for.
        off_t const pos = lseek(fd, (off_t)offset, SEEK_SET);
        return pos < 0 ? -1 : (int64_t)pos;
    }

    int Read(int fd, void *buffer, uint32_t size)
    {
        // fread semantics: fill the buffer completely or stop at EOF/error.
        char *ptr = static_cast<char *>(buffer);
        uint32_t total = 0;
        while (total < size)
        {
            ssize_t const r = read(fd, ptr + total, size - total);
            if (r < 0)
            {
                if (errno == EINTR)
                    continue;
                return total > 0 ? (int)total : -1;
            }
            if (r == 0)
                break; // EOF
            total += (uint32_t)r;
        }
        return (int)total;
    }

    int Write(int fd, const void *buffer, uint32_t size)
    {
        // fwrite semantics: push every byte or report how many landed.
        const char *ptr = static_cast<const char *>(buffer);
        uint32_t total = 0;
        while (total < size)
        {
            ssize_t const w = write(fd, ptr + total, size - total);
            if (w < 0)
            {
                if (errno == EINTR)
                    continue;
                return total > 0 ? (int)total : -1;
            }
            if (w == 0)
                break;
            total += (uint32_t)w;
        }
        return (int)total;
    }

    int SetSize(const std::string &path, uint64_t size)
    {
        // POSIX truncate(): growing zero-fills the new tail, shrinking drops
        // it. The parallel downloader only ever calls this to grow the .part
        // file up to a partition's start offset.
        return truncate(path.c_str(), (off_t)size);
    }

    void Close(int fd)
    {
        close(fd);
    }

    std::vector<char> Load(const std::string &path)
    {
        int fd = OpenRead(path);
        if (fd < 0)
            return std::vector<char>(0);
        const auto size = GetSize(path);
        std::vector<char> data(size);

        const auto read = Read(fd, data.data(), (uint32_t)data.size());
        Close(fd);
        if (read < 0)
            return std::vector<char>(0);

        data.resize(read+1);
        data[data.size()-1]=0;
        return data;
    }

    bool LoadText(std::vector<std::string> *lines, const std::string &path)
    {
        int fd = OpenRead(path);
        if (fd < 0)
            return false;

        lines->clear();

        char buffer[1024];
        int bytes_read;
        std::vector<char> line = std::vector<char>(0);
        do
        {
            bytes_read = Read(fd, buffer, sizeof(buffer));
            if (bytes_read < 0)
            {
                Close(fd);
                return false;
            }

            for (int i = 0; i < bytes_read; i++)
            {
                if (buffer[i] != '\r' && buffer[i] != '\n')
                {
                    line.push_back(buffer[i]);
                }
                else
                {
                    lines->push_back(std::string(line.data(), line.size()));
                    line = std::vector<char>(0);
                    if (buffer[i] == '\r' && buffer[i+1] == '\n')
                        i++;
                }
            }
        } while (bytes_read == 1024);
        if (line.size()>0)
            lines->push_back(std::string(line.data(), line.size()));
 
        Close(fd);
        if (lines->size() == 0)
            lines->push_back("");
        return true;
    }

    bool SaveText(std::vector<std::string> *lines, const std::string &path)
    {
        int fd = OpenRW(path);
        if (fd < 0)
            return false;

        char nl[1] = {'\n'};
        for (int i=0; i < lines->size(); i++)
        {
            Write(fd, lines->at(i).c_str(), lines->at(i).length());
            Write(fd, nl, 1);
        }

        Close(fd);

        return true;
    }

    bool Save(const std::string &path, const void *data, uint32_t size)
    {
        int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0777);
        if (fd < 0)
            return false;

        const char *data8 = static_cast<const char *>(data);
        while (size != 0)
        {
            int written = Write(fd, data8, size);
            if (written <= 0)
            {
                Close(fd);
                return false;
            }
            data8 += written;
            size -= written;
        }
        Close(fd);
        return true;
    }

    std::vector<std::string> ListFiles(const std::string &path)
    {
        DIR *fd = opendir(path.c_str());
        if (fd == NULL)
            return std::vector<std::string>(0);

        std::vector<std::string> out;
        while (true)
        {
            struct dirent *dirent;
            dirent = readdir(fd);
            if (dirent == NULL)
            {
                closedir(fd);
                return out;
            }

            if (strcmp(dirent->d_name, ".") == 0 || strcmp(dirent->d_name, "..") == 0)
            {
                continue;
            }

            if (dirent->d_type & DT_DIR)
            {
                std::vector<std::string> files = FS::ListFiles(path + "/" + dirent->d_name);
                for (std::vector<std::string>::iterator it = files.begin(); it != files.end();)
                {
                    out.push_back(std::string(dirent->d_name) + "/" + *it);
                    ++it;
                }
            }
            else
            {
                out.push_back(dirent->d_name);
            }
        }
        closedir(fd);
        return out;
    }

    int RmRecursive(const std::string &path)
    {
    #if defined(EZREMOTE_ENABLE_UI)
        if (stop_activity)
            return 1;
    #else
        bool stop_activity = false;
    #endif

        DIR *dfd = opendir(path.c_str());
        if (dfd != NULL)
        {
            struct dirent *dir = NULL;
            do
            {
                dir = readdir(dfd);
                if (dir == NULL || strcmp(dir->d_name, ".") == 0 || strcmp(dir->d_name, "..") == 0)
                {
                    continue;
                }

                char new_path[512];
                snprintf(new_path, 512, "%s%s%s", path.c_str(), hasEndSlash(path.c_str()) ? "" : "/", dir->d_name);

                if (dir->d_type & DT_DIR)
                {
                    int ret = RmRecursive(new_path);
                    if (ret <= 0)
                    {
                    #if defined(EZREMOTE_ENABLE_UI)
                        sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_DIR_MSG], new_path);
                    #endif
                        closedir(dfd);
                        return ret;
                    }
                }
                else
                {
                #if defined(EZREMOTE_ENABLE_UI)
                    snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DELETING], new_path);
                #endif
                    int ret = remove(new_path);
                    if (ret < 0)
                    {
                    #if defined(EZREMOTE_ENABLE_UI)
                        sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_FILE_MSG], new_path);
                    #endif
                        closedir(dfd);
                        return ret;
                    }
                }
            } while (dir != NULL && !stop_activity);

            closedir(dfd);

            if (stop_activity)
                return 0;

            int ret = rmdir(path.c_str());
            if (ret < 0)
            {
            #if defined(EZREMOTE_ENABLE_UI)
                sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_DIR_MSG], path.c_str());
            #endif
                return ret;
            }
        #if defined(EZREMOTE_ENABLE_UI)
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DELETED], path.c_str());
        #endif
        }
        else
        {
            int ret = remove(path.c_str());
            if (ret < 0)
            {
            #if defined(EZREMOTE_ENABLE_UI)
                sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_FILE_MSG], path.c_str());
            #endif
                return ret;
            }
        #if defined(EZREMOTE_ENABLE_UI)
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DELETED], path.c_str());
        #endif
        }

        return 1;
    }

    std::string GetPath(const std::string &ppath1, const std::string &ppath2)
    {
        std::string path1 = ppath1;
        std::string path2 = ppath2;
        path2 = Util::Rtrim(Util::Trim(path2, " "), "/");
        return path1 + "/" + path2;
    }

    int Head(const std::string &path, void *buffer, uint16_t len)
    {
        int fd = OpenRead(path);
        if (fd < 0)
            return 0;
        int ret = Read(fd, buffer, len);
        if (ret != len)
        {
            Close(fd);
            return 0;
        }
        Close(fd);
        return 1;
    }

    bool Copy(const std::string &from, const std::string &to)
    {
    #if !defined(EZREMOTE_ENABLE_UI)
        uint64_t bytes_to_download;
        uint64_t bytes_transfered;
    #endif
        MkDirs(to, true);
        if (from.compare(to) == 0)
            return true;

        int src = open(from.c_str(), O_RDONLY);
        if (src < 0)
        {
            return false;
        }

        struct stat file_stat = {0};
        if (stat(from.c_str(), &file_stat) != 0)
        {
            Close(src);
            return false;
        }

        bytes_to_download = file_stat.st_size;

        int dest = open(to.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0777);
        if (dest < 0)
        {
            Close(src);
            return false;
        }

        ssize_t bytes_read = 0;
        bytes_transfered = 0;
    #if defined(EZREMOTE_ENABLE_UI)
        prev_tick = Util::GetTick();
    #endif
        // 1 MiB block: one read+write pair per megabyte instead of per
        // 64 KiB. Syscall overhead is tiny next to device throughput, so
        // this only trims the loop count; the device still sets the speed.
        const size_t buf_size = 0x100000;
        unsigned char *buf = new unsigned char[buf_size];

        do
        {
            bytes_read = Read(src, buf, (uint32_t)buf_size);
            if (bytes_read < 0)
            {
                delete[] buf;
                Close(src);
                Close(dest);
                return false;
            }

            ssize_t bytes_written = Write(dest, buf, (uint32_t)bytes_read);
            if (bytes_written != bytes_read)
            {
                delete[] buf;
                Close(src);
                Close(dest);
                return false;
            }

            bytes_transfered += bytes_read;
        } while (bytes_transfered < bytes_to_download);

        delete[] buf;
        Close(src);
        Close(dest);
        return true;
    }

    bool Move(const std::string &from, const std::string &to)
    {
        if (from.compare(to) == 0)
            return true;

        errno = 0;
        int ret = rename(from.c_str(), to.c_str());
        if (ret != 0 && (errno == EXDEV || errno == EEXIST))
        {
            bool res = Copy(from, to);
            if (res)
                Rm(from);
            else
                return res;
        }

        return true;
    }
}
