/*
 * LullabyUserspace.h — userspace interface to the Lullaby LKM.
 *
 * Include this in the daemon (or any other privileged native process) to
 * communicate with /dev/lullaby via ioctl().
 *
 * Usage:
 *   LullabyDriver lkm;
 *   if (lkm.Open()) {
 *       lkm.ReadVirt(pid, remote_addr, &local_buf, sizeof(local_buf));
 *       lkm.WriteVirt(pid, remote_addr, &patch, sizeof(patch));
 *   }
 */

#pragma once

#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cerrno>

#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* ioctl definitions — MUST stay in sync with Lullaby.c                */
/* ------------------------------------------------------------------ */

#define LULLABY_MAGIC        'L'
#define LULLABY_DEVICE_PATH  "/dev/lullaby"

/* Physical memory request — absolute DRAM address */
struct LullabyPhysReq {
    uint64_t phys_addr;   /* physical address to access  */
    uint64_t user_buf;    /* pointer cast to uint64_t    */
    uint64_t size;        /* byte count                  */
};

/* Virtual memory request — VA inside a target process */
struct LullabyVirtReq {
    int32_t  pid;         /* target process PID          */
    uint32_t _pad;        /* explicit padding             */
    uint64_t remote_addr; /* VA in target process         */
    uint64_t user_buf;    /* pointer cast to uint64_t    */
    uint64_t size;        /* byte count                  */
};

#define LULLABY_IOC_PING       _IO  (LULLABY_MAGIC, 0)
#define LULLABY_IOC_PHYS_READ  _IOWR(LULLABY_MAGIC, 1, LullabyPhysReq)
#define LULLABY_IOC_PHYS_WRITE _IOW (LULLABY_MAGIC, 2, LullabyPhysReq)
#define LULLABY_IOC_VIRT_READ  _IOWR(LULLABY_MAGIC, 3, LullabyVirtReq)
#define LULLABY_IOC_VIRT_WRITE _IOW (LULLABY_MAGIC, 4, LullabyVirtReq)

/* ------------------------------------------------------------------ */
/* C++ driver wrapper                                                   */
/* ------------------------------------------------------------------ */

class LullabyDriver {
public:
    int fd = -1;

    /* Returns true if /dev/lullaby exists and is accessible */
    static bool IsAvailable() {
        return ::access(LULLABY_DEVICE_PATH, R_OK | W_OK) == 0;
    }

    /* Open the device. Returns true on success. */
    bool Open() {
        if (fd >= 0) return true;
        fd = ::open(LULLABY_DEVICE_PATH, O_RDWR | O_CLOEXEC);
        if (fd < 0) return false;
        /* Verify the driver responds */
        if (::ioctl(fd, LULLABY_IOC_PING) != 0) {
            Close();
            return false;
        }
        return true;
    }

    void Close() {
        if (fd >= 0) { ::close(fd); fd = -1; }
    }

    bool IsOpen() const { return fd >= 0; }

    /* ---- Virtual memory (cross-process) ---- */

    /**
     * ReadVirt — read `size` bytes from `remote_addr` in process `pid`
     *            into the local buffer `out`.
     * Returns true on success.
     */
    bool ReadVirt(int pid, uint64_t remote_addr, void* out, uint64_t size) {
        if (fd < 0) return false;
        LullabyVirtReq req{};
        req.pid         = pid;
        req.remote_addr = remote_addr;
        req.user_buf    = (uint64_t)(uintptr_t)out;
        req.size        = size;
        return ::ioctl(fd, LULLABY_IOC_VIRT_READ, &req) == 0;
    }

    /**
     * WriteVirt — write `size` bytes from local buffer `in` to
     *             `remote_addr` in process `pid`.
     * Returns true on success.
     */
    bool WriteVirt(int pid, uint64_t remote_addr, const void* in, uint64_t size) {
        if (fd < 0) return false;
        LullabyVirtReq req{};
        req.pid         = pid;
        req.remote_addr = remote_addr;
        req.user_buf    = (uint64_t)(uintptr_t)in;
        req.size        = size;
        return ::ioctl(fd, LULLABY_IOC_VIRT_WRITE, &req) == 0;
    }

    /* ---- Convenience typed helpers ---- */

    template<typename T>
    bool Read(int pid, uint64_t addr, T& out) {
        return ReadVirt(pid, addr, &out, sizeof(T));
    }

    template<typename T>
    bool Write(int pid, uint64_t addr, const T& val) {
        return WriteVirt(pid, addr, &val, sizeof(T));
    }

    /* ---- Physical memory (absolute DRAM) ---- */

    bool ReadPhys(uint64_t phys_addr, void* out, uint64_t size) {
        if (fd < 0) return false;
        LullabyPhysReq req{};
        req.phys_addr = phys_addr;
        req.user_buf  = (uint64_t)(uintptr_t)out;
        req.size      = size;
        return ::ioctl(fd, LULLABY_IOC_PHYS_READ, &req) == 0;
    }

    bool WritePhys(uint64_t phys_addr, const void* in, uint64_t size) {
        if (fd < 0) return false;
        LullabyPhysReq req{};
        req.phys_addr = phys_addr;
        req.user_buf  = (uint64_t)(uintptr_t)in;
        req.size      = size;
        return ::ioctl(fd, LULLABY_IOC_PHYS_WRITE, &req) == 0;
    }

    ~LullabyDriver() { Close(); }
};
