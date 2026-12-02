#include "mapped_file.h"

#include <cstring>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fvm {

MappedFile::~MappedFile()
{
    close();
}

MappedFile::MappedFile(MappedFile&& other) noexcept
    : _data(other._data), _size(other._size), _path(std::move(other._path))
{
#ifdef _WIN32
    _fileHandle = other._fileHandle;
    _mappingHandle = other._mappingHandle;
    other._fileHandle = nullptr;
    other._mappingHandle = nullptr;
#else
    _fd = other._fd;
    other._fd = -1;
#endif
    other._data = nullptr;
    other._size = 0;
}

MappedFile& MappedFile::operator=(MappedFile&& other) noexcept
{
    if (this == &other) return *this;
    close();
    _data = other._data;
    _size = other._size;
    _path = std::move(other._path);
#ifdef _WIN32
    _fileHandle = other._fileHandle;
    _mappingHandle = other._mappingHandle;
    other._fileHandle = nullptr;
    other._mappingHandle = nullptr;
#else
    _fd = other._fd;
    other._fd = -1;
#endif
    other._data = nullptr;
    other._size = 0;
    return *this;
}

#ifdef _WIN32

bool MappedFile::open(const std::string& path, std::string* error)
{
    close();

    std::wstring widePath(path.begin(), path.end());
    HANDLE file = CreateFileW(widePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        if (error) *error = "cannot open file: " + path;
        return false;
    }

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(file, &fileSize) || fileSize.QuadPart <= 0)
    {
        CloseHandle(file);
        if (error) *error = "file is empty or its size is unknown: " + path;
        return false;
    }

    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (mapping == nullptr)
    {
        CloseHandle(file);
        if (error) *error = "CreateFileMapping failed for: " + path;
        return false;
    }

    void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    if (view == nullptr)
    {
        CloseHandle(mapping);
        CloseHandle(file);
        if (error) *error = "MapViewOfFile failed for: " + path;
        return false;
    }

    _fileHandle = file;
    _mappingHandle = mapping;
    _data = static_cast<const uint8_t*>(view);
    _size = static_cast<size_t>(fileSize.QuadPart);
    _path = path;
    return true;
}

void MappedFile::close()
{
    if (_data) UnmapViewOfFile(_data);
    if (_mappingHandle) CloseHandle(static_cast<HANDLE>(_mappingHandle));
    if (_fileHandle) CloseHandle(static_cast<HANDLE>(_fileHandle));
    _data = nullptr;
    _size = 0;
    _mappingHandle = nullptr;
    _fileHandle = nullptr;
}

#else

bool MappedFile::open(const std::string& path, std::string* error)
{
    close();

    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0)
    {
        if (error) *error = "cannot open file: " + path;
        return false;
    }

    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size <= 0)
    {
        ::close(fd);
        if (error) *error = "file is empty or its size is unknown: " + path;
        return false;
    }

    void* view = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    if (view == MAP_FAILED)
    {
        ::close(fd);
        if (error) *error = "mmap failed for: " + path;
        return false;
    }

    _fd = fd;
    _data = static_cast<const uint8_t*>(view);
    _size = static_cast<size_t>(st.st_size);
    _path = path;
    return true;
}

void MappedFile::close()
{
    if (_data) ::munmap(const_cast<uint8_t*>(_data), _size);
    if (_fd >= 0) ::close(_fd);
    _data = nullptr;
    _size = 0;
    _fd = -1;
}

#endif

} // namespace fvm
