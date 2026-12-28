// SPDX-License-Identifier: GPL-3.0-or-later
// A copy of the guest's memory in a file (nxrt/guest_snapshot.h). Layout: a 64 KiB header, the memory (sparse, each piece at a 64 KiB
// boundary, the heap once however many views it has), then the table of pieces.
#include "nxrt/guest_snapshot.h"

#include "nxrt/memory.h"

#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>

#include "nxrt/os/vm.h"
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#endif

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <vector>

namespace nxrt::snapshot {
namespace {
constexpr char kMagic[8] = {'N', 'X', 'S', 'N', 'A', 'P', '0', '1'};
constexpr uint64_t kUnit = mem::kAllocGranularity;
constexpr uint64_t kFirst = mem::kAliasBase, kEnd = mem::kKernelBase + mem::kKernelSize;

struct Header {
    char magic[8];
    uint64_t pieces, table;
    Registers regs;
};
struct Piece {
    uint64_t address, size, offset;       // offset: in the file
};

bool empty(const uint8_t* p) {
    const auto* w = reinterpret_cast<const uint64_t*>(p);
    for (uint64_t i = 0; i < kUnit / 8; i += 8)
        if (w[i] | w[i + 1] | w[i + 2] | w[i + 3] | w[i + 4] | w[i + 5] | w[i + 6] | w[i + 7]) return false;
    return true;
}

// What the system is asked for. Each of these says in err which step failed.
#ifdef _WIN32
bool fail(std::string* err, const char* what) {
    if (err) *err = std::string(what) + ": error " + std::to_string(GetLastError());
    return false;
}
struct File {
    HANDLE h = INVALID_HANDLE_VALUE, section = nullptr;
    ~File() {
        if (section) CloseHandle(section);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    bool create(const std::string& file, std::string* err) {
        h = CreateFileW(std::filesystem::path(file).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return fail(err, "create the file");
        DWORD got = 0;
        return DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &got, nullptr) || fail(err, "make the file sparse");
    }
    bool open(const std::string& file, std::string* err) {
        h = CreateFileW(std::filesystem::path(file).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        return h != INVALID_HANDLE_VALUE || fail(err, "open the file");
    }
    bool put(uint64_t offset, const void* data, uint64_t bytes) {
        const auto* p = static_cast<const uint8_t*>(data);
        while (bytes) {
            OVERLAPPED o = {};
            o.Offset = static_cast<DWORD>(offset);
            o.OffsetHigh = static_cast<DWORD>(offset >> 32);
            DWORD done = 0;
            if (!WriteFile(h, p, static_cast<DWORD>(std::min<uint64_t>(bytes, 1u << 20)), &done, &o) || !done) return false;
            p += done;
            offset += done;
            bytes -= done;
        }
        return true;
    }
    bool get(uint64_t offset, void* data, uint64_t bytes) {
        OVERLAPPED o = {};
        o.Offset = static_cast<DWORD>(offset);
        o.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD got = 0;
        return ReadFile(h, data, static_cast<DWORD>(bytes), &got, &o) && got == bytes;
    }
    bool resize(uint64_t bytes) {
        LARGE_INTEGER size;
        size.QuadPart = static_cast<LONGLONG>(bytes);
        return SetFilePointerEx(h, size, nullptr, FILE_BEGIN) && SetEndOfFile(h);
    }
    bool size(uint64_t& bytes) {
        LARGE_INTEGER length;
        if (!GetFileSizeEx(h, &length)) return false;
        bytes = static_cast<uint64_t>(length.QuadPart);
        return true;
    }
    bool ready_to_map(std::string* err) {
        section = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
        return section || fail(err, "map the file");
    }
    bool map(const Piece& p) {
        return MapViewOfFileEx(section, FILE_MAP_READ, static_cast<DWORD>(p.offset >> 32), static_cast<DWORD>(p.offset), p.size, reinterpret_cast<void*>(p.address)) != nullptr;
    }
};
// Up to where memory is as it is at `at`, and whether it can be read.
bool region(uint64_t at, uint64_t& end, bool& readable) {
    MEMORY_BASIC_INFORMATION m = {};
    if (VirtualQuery(reinterpret_cast<void*>(at), &m, sizeof m) != sizeof m || !m.RegionSize) return false;
    end = reinterpret_cast<uint64_t>(m.BaseAddress) + m.RegionSize;
    readable = m.State == MEM_COMMIT && (m.Protect & 0xff) != PAGE_NOACCESS && (m.Protect & 0xff) != PAGE_EXECUTE && !(m.Protect & PAGE_GUARD);
    return true;
}
#else
bool fail(std::string* err, const char* what) {
    if (err) *err = std::string(what) + ": error " + std::to_string(errno);
    return false;
}
struct File {
    int fd = -1;
    ~File() { if (fd >= 0) close(fd); }
    bool create(const std::string& file, std::string* err) {   // what is not written stays a hole
        fd = ::open(file.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        return fd >= 0 || fail(err, "create the file");
    }
    bool open(const std::string& file, std::string* err) {
        fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
        return fd >= 0 || fail(err, "open the file");
    }
    bool put(uint64_t offset, const void* data, uint64_t bytes) {
        const auto* p = static_cast<const uint8_t*>(data);
        while (bytes) {
            const ssize_t done = pwrite(fd, p, std::min<uint64_t>(bytes, 1u << 20), static_cast<off_t>(offset));
            if (done < 0 && errno == EINTR) continue;
            if (done <= 0) return false;
            p += done;
            offset += static_cast<uint64_t>(done);
            bytes -= static_cast<uint64_t>(done);
        }
        return true;
    }
    bool get(uint64_t offset, void* data, uint64_t bytes) {
        auto* p = static_cast<uint8_t*>(data);
        while (bytes) {
            const ssize_t done = pread(fd, p, bytes, static_cast<off_t>(offset));
            if (done < 0 && errno == EINTR) continue;
            if (done <= 0) return false;
            p += done;
            offset += static_cast<uint64_t>(done);
            bytes -= static_cast<uint64_t>(done);
        }
        return true;
    }
    bool resize(uint64_t bytes) { return ftruncate(fd, static_cast<off_t>(bytes)) == 0; }
    bool size(uint64_t& bytes) {
        struct stat st = {};
        if (fstat(fd, &st) != 0) return false;
        bytes = static_cast<uint64_t>(st.st_size);
        return true;
    }
    bool ready_to_map(std::string*) { return true; }
    bool map(const Piece& p) {
        void* const want = reinterpret_cast<void*>(p.address);
        void* const got = mmap(want, p.size, PROT_READ, MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd, static_cast<off_t>(p.offset));
        if (got == want) return true;
        if (got != MAP_FAILED) munmap(got, p.size), errno = EEXIST;      // a kernel that does not know the flag has put it elsewhere
        return false;
    }
};
bool region(uint64_t at, uint64_t& end, bool& readable) {
    os::VmInfo m;
    if (!os::vm_query(reinterpret_cast<const void*>(at), &m) || !m.size) return false;
    end = reinterpret_cast<uint64_t>(m.base) + m.size;
    readable = m.committed && m.prot != os::Prot::None && m.prot != os::Prot::X;
    return true;
}
#endif
}  // namespace

bool write(const std::string& file, const Registers& regs, std::string* err) {
    File f;
    if (!f.create(file, err)) return false;

    const uint64_t heap = kUnit;                              // the heap's place in the file
    uint64_t next = heap + mem::kHeapMax;
    std::vector<Piece> pieces;
    std::vector<uint8_t> unit(kUnit);
    for (uint64_t at = kFirst; at < kEnd;) {
        uint64_t end = 0;
        bool readable = false;
        if (!region(at, end, readable)) break;
        end = std::min(end, kEnd);
        if (readable) {
            const uint64_t base = at & ~(kUnit - 1), size = (end - base + kUnit - 1) & ~(kUnit - 1);
            uint64_t section = 0, offset;
            const bool in_heap = at >= mem::kHeapBase && at < mem::kHeapBase + mem::kHeapMax;
            const bool alias = !in_heap && mem::heap_offset_of(at, &section);
            if (in_heap) offset = heap + (base - mem::kHeapBase);
            else if (alias) offset = heap + section - (at - base);
            else if (!pieces.empty() && pieces.back().address + pieces.back().size > base) offset = pieces.back().offset + (base - pieces.back().address);
            else offset = next;
            // Neighbours that continue each other become one piece. Pages inside a piece that are not there read as zero.
            if (!pieces.empty() && pieces.back().address + pieces.back().size >= base && pieces.back().offset + (base - pieces.back().address) == offset)
                pieces.back().size = std::max(pieces.back().size, base + size - pieces.back().address);
            else
                pieces.push_back({base, size, offset});
            if (!in_heap && !alias) next = std::max(next, offset + size);
            for (uint64_t u = base; u < end; u += kUnit) {
                // A view of heap pages that the heap itself has closed is the only way to their contents.
                if (alias && mem::is_mapped(mem::kHeapBase + (offset - heap) + (u - base), kUnit)) continue;
                const uint64_t from = std::max(u, at), to = std::min(u + kUnit, end);
                std::memset(unit.data(), 0, kUnit);
                std::memcpy(unit.data(), reinterpret_cast<const void*>(from), to - from);
                if (!empty(unit.data()) && !f.put(offset + (from - base), unit.data(), to - from)) return fail(err, "write the memory");
            }
        }
        at = end;
    }
    Header h = {};
    std::memcpy(h.magic, kMagic, sizeof kMagic);
    h.pieces = pieces.size();
    h.table = next;
    h.regs = regs;
    if (!f.resize(next + ((pieces.size() * sizeof(Piece) + kUnit) & ~(kUnit - 1))) || !f.put(next, pieces.data(), pieces.size() * sizeof(Piece)) || !f.put(0, &h, sizeof h))
        return fail(err, "write the table");
    return true;
}

bool map(const std::string& file, Registers* regs, std::string* err) {
    File f;
    if (!f.open(file, err)) return false;
    Header h = {};
    if (!f.get(0, &h, sizeof h) || std::memcmp(h.magic, kMagic, sizeof kMagic) || h.pieces > 1u << 20) {
        if (err) *err = "not a snapshot of this version";
        return false;
    }
    std::vector<Piece> pieces(h.pieces);
    if (!f.get(h.table, pieces.data(), pieces.size() * sizeof(Piece))) return fail(err, "read the table");
    if (!f.ready_to_map(err)) return false;
    uint64_t total = 0;
    if (!f.size(total)) return fail(err, "size of the file");
    for (const Piece& p : pieces) {
        if (!p.size || (p.address | p.offset | p.size) % kUnit || p.address < kFirst || p.address >= kEnd || p.size > kEnd - p.address || p.offset > total ||
            p.size > total - p.offset) {
            if (err) *err = "damaged table";
            return false;
        }
        if (!f.map(p)) return fail(err, "place a piece at its address");
    }
    *regs = h.regs;
    return true;
}
}  // namespace nxrt::snapshot
