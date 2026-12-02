// Read-only memory-mapped file (Windows CreateFileMapping / POSIX mmap).
//
// Used by the FVM loader to hand out zero-copy views into the on-disk data:
// the geometry, index and instance arrays are never copied into the heap.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace fvm {

class MappedFile
{
public:
    MappedFile() = default;
    ~MappedFile();

    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    MappedFile(MappedFile&& other) noexcept;
    MappedFile& operator=(MappedFile&& other) noexcept;

    // Maps the whole file read-only. Returns false and fills `error` on
    // failure. An empty file is rejected (nothing to map).
    bool open(const std::string& path, std::string* error = nullptr);
    void close();

    bool valid() const { return _data != nullptr; }
    const uint8_t* data() const { return _data; }
    size_t size() const { return _size; }

    // Typed accessor; caller is responsible for the bounds check.
    template <typename T>
    const T* at(size_t byteOffset) const
    {
        return reinterpret_cast<const T*>(_data + byteOffset);
    }

    const std::string& path() const { return _path; }

private:
    const uint8_t* _data = nullptr;
    size_t _size = 0;
    std::string _path;

#ifdef _WIN32
    void* _fileHandle = nullptr;
    void* _mappingHandle = nullptr;
#else
    int _fd = -1;
#endif
};

} // namespace fvm
