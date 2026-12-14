#include "output/AsyncFileWriter.h"

#include "core/Log.h"
#include "core/Utf.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace rec {

AsyncFileWriter::~AsyncFileWriter() {
    if (file_ >= 0) discard();
    for (auto& b : buffers_) std::free(b.data);
}

bool AsyncFileWriter::open(const std::filesystem::path& path) {
    path_ = path;
    // O_DIRECT keeps a large save from pushing the game's files out of the page cache. Some file
    // systems refuse it (tmpfs, some FUSE); there the writes are buffered and dropped from the
    // cache after closing.
    file_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_DIRECT, 0644);
    direct_ = file_ >= 0;
    if (file_ < 0 && errno == EINVAL) file_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (file_ < 0) {
        log::error("writer: cannot create {} (errno {})", pathToUtf8(path), errno);
        return false;
    }
    struct stat st{};
    if (fstat(file_, &st) == 0) sectorSize_ = std::clamp<size_t>(static_cast<size_t>(st.st_blksize), 512, 65536);
    sectorSize_ = std::max<size_t>(sectorSize_, 4096); // safe for every device's logical block size

    for (auto& b : buffers_) {
        if (!b.data) b.data = static_cast<uint8_t*>(std::aligned_alloc(65536, kBufferSize));
        if (!b.data) return false;
        b.used = 0;
        b.pending = false;
    }
    current_ = 0;
    position_ = fileOffset_ = 0;
    failed_ = false;
    return true;
}

bool AsyncFileWriter::submit(Buffer& b, size_t bytes) {
    b.cb = {};
    b.cb.aio_fildes = file_;
    b.cb.aio_buf = b.data;
    b.cb.aio_nbytes = bytes;
    b.cb.aio_offset = static_cast<off_t>(fileOffset_);
    if (aio_write(&b.cb) != 0) {
        log::error("writer: write failed (errno {})", errno);
        failed_ = true;
        return false;
    }
    b.pending = true;
    fileOffset_ += bytes;
    return true;
}

bool AsyncFileWriter::wait(Buffer& b) {
    if (!b.pending) return true;
    b.pending = false;
    const aiocb* list[1] = {&b.cb};
    while (aio_error(&b.cb) == EINPROGRESS) aio_suspend(list, 1, nullptr);
    const int err = aio_error(&b.cb);
    const ssize_t done = aio_return(&b.cb);
    if (err != 0 || done != static_cast<ssize_t>(b.cb.aio_nbytes)) {
        log::error("writer: write failed (errno {}, {} of {} bytes)", err, done, b.cb.aio_nbytes);
        failed_ = true;
        return false;
    }
    b.used = 0;
    return true;
}

bool AsyncFileWriter::write(std::span<const uint8_t> bytes) {
    if (failed_ || file_ < 0) return false;
    while (!bytes.empty()) {
        Buffer& b = buffers_[current_];
        const size_t n = std::min(bytes.size(), kBufferSize - b.used);
        std::memcpy(b.data + b.used, bytes.data(), n);
        b.used += n;
        bytes = bytes.subspan(n);
        position_ += n;
        if (b.used == kBufferSize) {
            if (!submit(b, kBufferSize)) return false;
            current_ ^= 1;
            if (!wait(buffers_[current_])) return false; // the other buffer must be free to refill
        }
    }
    return true;
}

bool AsyncFileWriter::close(const WallTime* creationTime) {
    if (file_ < 0) return false;
    Buffer& b = buffers_[current_];
    bool ok = !failed_;
    if (ok && b.used > 0) {
        // Direct writes must be whole sectors: pad, then trim the file to its real size.
        const size_t padded = direct_ ? (b.used + sectorSize_ - 1) / sectorSize_ * sectorSize_ : b.used;
        std::memset(b.data + b.used, 0, padded - b.used);
        ok = submit(b, padded);
    }
    for (auto& buf : buffers_) ok = wait(buf) && ok;
    if (ok) ok = ftruncate(file_, static_cast<off_t>(position_)) == 0;
    if (ok) ok = fdatasync(file_) == 0;
    if (ok && !direct_) posix_fadvise(file_, 0, 0, POSIX_FADV_DONTNEED); // written: let the cache go
    if (ok && creationTime) {
        const int64_t t = creationTime->unix100ns;
        timespec times[2];
        times[0].tv_sec = times[1].tv_sec = static_cast<time_t>(t / 10'000'000);
        times[0].tv_nsec = times[1].tv_nsec = static_cast<long>(t % 10'000'000) * 100;
        futimens(file_, times); // cosmetic; ignore failure
    }
    ::close(file_);
    file_ = -1;
    if (!ok) {
        log::error("writer: finishing {} failed", pathToUtf8(path_));
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }
    return ok;
}

void AsyncFileWriter::discard() {
    if (file_ < 0) return;
    aio_cancel(file_, nullptr);
    for (auto& b : buffers_) {
        if (b.pending) {
            const aiocb* list[1] = {&b.cb};
            while (aio_error(&b.cb) == EINPROGRESS) aio_suspend(list, 1, nullptr);
            aio_return(&b.cb);
            b.pending = false;
        }
        b.used = 0;
    }
    ::close(file_);
    file_ = -1;
    std::error_code ec;
    std::filesystem::remove(path_, ec);
}

} // namespace rec
