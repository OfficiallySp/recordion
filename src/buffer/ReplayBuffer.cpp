#include "buffer/ReplayBuffer.h"

#include "core/Log.h"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#endif

#include <algorithm>
#include <cstring>

namespace rec {

size_t replayBufferBytes(uint32_t seconds, uint32_t gopSeconds, uint32_t videoPeakKbps, uint32_t audioKbps) {
    // One extra GOP so a full-length clip can still start on a keyframe.
    const uint64_t span = uint64_t{seconds} + gopSeconds + 1;
    const uint64_t bytes = span * (uint64_t{videoPeakKbps} + audioKbps) * 1000 / 8;
    return static_cast<size_t>(bytes + bytes / 4);
}

ReplayBuffer::~ReplayBuffer() { releaseArena(); }

bool ReplayBuffer::init(const Options& o) {
    std::scoped_lock lock(mutex_);
    releaseArena();
    // 2 MB commit chunks for real buffers; 64 KB (the allocation granularity) for tiny ones.
    chunk_ = o.capacityBytes >= (32u << 20) ? (2u << 20) : (64u << 10);
    capacity_ = (o.capacityBytes + chunk_ - 1) / chunk_ * chunk_;
    maxDuration_ = o.maxDuration100ns;

#ifdef _WIN32
    if (o.storage == BufferStorage::Disk) {
        // A temporary, delete-on-close mapping: the memory manager keeps it in RAM while memory is
        // plentiful and spills to disk under pressure, instead of growing our commit charge.
        std::error_code ec;
        std::filesystem::create_directories(o.diskDirectory, ec);
        const auto path = o.diskDirectory / L"replay-buffer.tmp";
        file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            file_ = nullptr;
            log::error("replay: cannot create buffer file (error {})", GetLastError());
            return false;
        }
        const ULARGE_INTEGER size{.QuadPart = capacity_};
        mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READWRITE, size.HighPart, size.LowPart, nullptr);
        if (mapping_) arena_ = static_cast<uint8_t*>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, capacity_));
    } else {
        // Address space only; chunks are committed as they are written (see commit()).
        arena_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, capacity_, MEM_RESERVE, PAGE_NOACCESS));
        committed_.assign(capacity_ / chunk_, 0);
        deadChunks_ = 0;
    }
    if (!arena_) {
        log::error("replay: cannot allocate {} MB buffer (error {})", capacity_ >> 20, GetLastError());
        releaseArena();
        return false;
    }
#else
    if (o.storage == BufferStorage::Disk) {
        // An unnamed temporary file, gone when closed. Unlike Windows' temporary files, the kernel
        // writes its dirty pages back in the background, but they stay cached while RAM is plentiful
        // and are dropped under pressure instead of adding to it.
        std::error_code ec;
        std::filesystem::create_directories(o.diskDirectory, ec);
        const int fd = ::open(o.diskDirectory.c_str(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
        if (fd < 0 || ftruncate(fd, static_cast<off_t>(capacity_)) != 0) {
            log::error("replay: cannot create buffer file (errno {})", errno);
            if (fd >= 0) ::close(fd);
            return false;
        }
        void* p = mmap(nullptr, capacity_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd); // the mapping keeps the file alive
        arena_ = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
    } else {
        // Address space only; chunks are committed as they are written (see commit()).
        void* p = mmap(nullptr, capacity_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        arena_ = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
        committed_.assign(capacity_ / chunk_, 0);
        deadChunks_ = 0;
    }
    if (!arena_) {
        log::error("replay: cannot allocate {} MB buffer (errno {})", capacity_ >> 20, errno);
        releaseArena();
        return false;
    }
#endif
    log::info("replay: up to {} MB in {}", capacity_ >> 20,
              o.storage == BufferStorage::Disk ? "a temp file" : "RAM, committed as it fills");
    return true;
}

void ReplayBuffer::releaseArena() {
    // Snapshots and readers keep the buffer alive, so by now no pin is left.
    for (Pin* p : pins_) p->aborted.store(true, std::memory_order_release);
    pins_.clear();
    packets_.clear();
    head_ = 0;
#ifdef _WIN32
    if (mapping_) {
        if (arena_) UnmapViewOfFile(arena_);
        CloseHandle(mapping_);
        mapping_ = nullptr;
    } else if (arena_) {
        VirtualFree(arena_, 0, MEM_RELEASE);
    }
    arena_ = nullptr;
    committed_.clear();
    if (file_) {
        CloseHandle(file_);
        file_ = nullptr;
    }
#else
    if (arena_) munmap(arena_, capacity_);
    arena_ = nullptr;
    committed_.clear();
#endif
}

void ReplayBuffer::clear() {
    std::scoped_lock lock(mutex_);
    for (Pin* p : pins_) p->aborted.store(true, std::memory_order_release);
    packets_.clear();
    std::fill(std::begin(newestPts_), std::end(newestPts_), 0);
}

bool ReplayBuffer::evictFor(uint64_t newEnd, int64_t newestPts) {
    uint64_t pinFrom = UINT64_MAX;
    for (const Pin* p : pins_)
        if (!p->aborted.load(std::memory_order_acquire)) pinFrom = std::min(pinFrom, p->from);

    while (!packets_.empty()) {
        const BufferedPacket& front = packets_.front();
        const bool needSpace = newEnd - front.offset > capacity_;
        const bool tooOld = maxDuration_ > 0 && newestPts - front.pts > maxDuration_;
        if (!needSpace && !tooOld) break;
        if (front.offset >= pinFrom) {
            if (needSpace) return false; // a save is reading this data
            break;                       // old but pinned: keep it until the save ends
        }
        packets_.pop_front();
    }
    return packets_.empty() || newEnd - packets_.front().offset <= capacity_;
}

void ReplayBuffer::append(uint8_t track, int64_t pts, bool keyframe, uint32_t segment, std::span<const uint8_t> data) {
    std::scoped_lock lock(mutex_);
    if (!arena_ || data.empty() || data.size() > capacity_ / 4 || track >= 4) return;

    // Packets are stored contiguously: skip to the start of the arena if this one would wrap.
    uint64_t offset = head_;
    const size_t phys = offset % capacity_;
    if (phys + data.size() > capacity_) offset += capacity_ - phys;

    const int64_t newest = std::max(pts, newestPts_[kVideoTrack]);
    if (!evictFor(offset + data.size(), newest)) {
        // Pinned data is in the way: give the space back by aborting the saves that hold it.
        for (Pin* p : pins_) {
            if (!p->aborted.exchange(true)) {
                ++abortedSnapshots_;
                log::warn("replay: buffer full while saving; save aborted");
            }
        }
        ++dropped_;
        return; // the aborted saves unpin shortly; until then, drop rather than overwrite
    }

    if (!commit(offset, data.size())) {
        ++dropped_; // out of memory: lose this packet rather than crash
        return;
    }
    std::memcpy(physical(offset), data.data(), data.size());
    packets_.push_back({nextSeq_++, offset, static_cast<uint32_t>(data.size()), pts, segment, track, keyframe});
    head_ = offset + data.size();
    decommitDead();
    newestPts_[track] = std::max(newestPts_[track], pts);
    newestSegment_ = std::max(newestSegment_, segment);
}

bool ReplayBuffer::commit(uint64_t offset, size_t size) {
    if (committed_.empty()) return true; // file-backed: the memory manager handles it
    const uint64_t chunks = committed_.size();
    for (uint64_t c = offset / chunk_; c <= (offset + size - 1) / chunk_; ++c) {
        const size_t i = static_cast<size_t>(c % chunks);
        if (committed_[i]) continue;
#ifdef _WIN32
        if (!VirtualAlloc(arena_ + i * chunk_, chunk_, MEM_COMMIT, PAGE_READWRITE)) {
            log::error("replay: out of memory committing the buffer");
            return false;
        }
#else
        // Fault the chunk in now: running out of memory then fails here, gracefully, instead of
        // inviting the OOM killer in the middle of a memcpy.
        if (madvise(arena_ + i * chunk_, chunk_, MADV_POPULATE_WRITE) != 0 && errno != EINVAL) {
            log::error("replay: out of memory committing the buffer");
            return false;
        }
#endif
        committed_[i] = 1;
    }
    return true;
}

void ReplayBuffer::decommitDead() {
    if (committed_.empty() || packets_.empty()) return;
    // Everything before the oldest packet still held (pins keep their packets) is dead.
    const uint64_t chunks = committed_.size();
    const uint64_t firstLive = packets_.front().offset / chunk_;
    const uint64_t lastLive = (head_ - 1) / chunk_;
    for (uint64_t c = std::max(deadChunks_, firstLive > chunks ? firstLive - chunks : 0); c < firstLive; ++c) {
        if (c + chunks <= lastLive) continue; // the same physical chunk is live again (ring wrapped onto it)
        const size_t i = static_cast<size_t>(c % chunks);
        if (!committed_[i]) continue;
#ifdef _WIN32
        VirtualFree(arena_ + i * chunk_, chunk_, MEM_DECOMMIT);
#else
        madvise(arena_ + i * chunk_, chunk_, MADV_DONTNEED); // back to zero pages; RAM returned
#endif
        committed_[i] = 0;
    }
    deadChunks_ = std::max(deadChunks_, firstLive);
}

std::shared_ptr<ReplayBuffer::Snapshot> ReplayBuffer::snapshot(int64_t from, int64_t to, uint32_t segment,
                                                               int64_t audioPreroll) {
    std::scoped_lock lock(mutex_);
    if (packets_.empty()) return nullptr;
    if (segment == 0) segment = newestSegment_;

    // Newest keyframe at or before `from`; otherwise the oldest keyframe still held.
    const BufferedPacket* start = nullptr;
    for (const auto& p : packets_) {
        if (p.track != kVideoTrack || !p.keyframe || p.segment != segment) continue;
        if (p.pts <= from || !start) start = &p;
        if (p.pts > from) break;
    }
    if (!start || start->pts > to) return nullptr;

    auto snap = std::shared_ptr<Snapshot>(new Snapshot());
    snap->segment = segment;
    snap->owner_ = this;
    snap->keepAlive_ = weak_from_this().lock(); // null when the buffer isn't shared (tests)
    for (const auto& [id, info] : segments_)
        if (id == segment) snap->info = info;
    // Audio and video arrive with different latencies, so audio from after the keyframe can sit
    // earlier in the arena: select by timestamp, then pin from the first selected byte.
    const int64_t startPts = start->pts;
    for (const auto& p : packets_) {
        const int64_t first = p.track == kVideoTrack ? startPts : startPts - audioPreroll;
        if (p.segment == segment && p.pts >= first && p.pts <= to) snap->packets.push_back(p);
    }
    snap->pin_.from = snap->packets.front().offset; // packets_ is in offset order
    pins_.push_back(&snap->pin_);
    return snap;
}

std::shared_ptr<ReplayBuffer::Reader> ReplayBuffer::openReader(int64_t from, int64_t audioPreroll) {
    std::scoped_lock lock(mutex_);
    const BufferedPacket* start = nullptr;
    for (const auto& p : packets_) {
        if (p.track != kVideoTrack || !p.keyframe || p.segment != newestSegment_) continue;
        if (p.pts <= from || !start) start = &p;
        if (p.pts > from) break;
    }
    if (!start) return nullptr;

    auto reader = std::shared_ptr<Reader>(new Reader());
    reader->owner_ = this;
    reader->keepAlive_ = weak_from_this().lock();
    reader->startPts_ = start->pts;
    reader->segment_ = start->segment;
    reader->nextSeq_ = start->seq;
    reader->pin_.from = start->offset;
    // Audio of the pre-roll may have been appended before the keyframe.
    for (const auto& p : packets_) {
        if (p.seq >= start->seq) break;
        if (p.track != kVideoTrack && p.pts >= start->pts - audioPreroll) {
            reader->nextSeq_ = p.seq;
            reader->pin_.from = p.offset;
            break;
        }
    }
    pins_.push_back(&reader->pin_);
    return reader;
}

void ReplayBuffer::read(Reader& reader, std::vector<BufferedPacket>& out) {
    std::scoped_lock lock(mutex_);
    if (packets_.empty()) return;
    if (packets_.front().seq > reader.nextSeq_) {
        reader.pin_.aborted.store(true, std::memory_order_release); // fell behind: data is gone
        return;
    }
    const auto it = std::ranges::lower_bound(packets_, reader.nextSeq_, {}, &BufferedPacket::seq);
    out.insert(out.end(), it, packets_.end());
    reader.nextSeq_ = packets_.back().seq + 1;
}

void ReplayBuffer::release(Reader& reader, uint64_t offset) {
    std::scoped_lock lock(mutex_);
    reader.pin_.from = std::max(reader.pin_.from, offset);
}

void ReplayBuffer::setSegmentInfo(uint32_t segment, std::shared_ptr<const SegmentInfo> info) {
    std::scoped_lock lock(mutex_);
    std::erase_if(segments_, [&](const auto& e) { return e.first == segment; });
    segments_.emplace_back(segment, std::move(info));
    if (segments_.size() > 16) segments_.erase(segments_.begin()); // old segments are long evicted
}

std::shared_ptr<const SegmentInfo> ReplayBuffer::segmentInfo(uint32_t segment) const {
    std::scoped_lock lock(mutex_);
    for (const auto& [id, info] : segments_)
        if (id == segment) return info;
    return nullptr;
}

void ReplayBuffer::unpin(Pin* pin) {
    std::scoped_lock lock(mutex_);
    std::erase(pins_, pin);
}

ReplayBuffer::Snapshot::~Snapshot() {
    if (owner_) owner_->unpin(&pin_);
}

ReplayBuffer::Reader::~Reader() {
    if (owner_) owner_->unpin(&pin_);
}

std::span<const uint8_t> ReplayBuffer::Reader::bytes(const BufferedPacket& p) const {
    if (!owner_) return {};
    return {owner_->physical(p.offset), p.size};
}

std::span<const uint8_t> ReplayBuffer::Snapshot::bytes(const BufferedPacket& p) const {
    if (!owner_) return {};
    return {owner_->physical(p.offset), p.size};
}

ReplayBuffer::Stats ReplayBuffer::stats() const {
    std::scoped_lock lock(mutex_);
    Stats s;
    s.capacityBytes = capacity_;
    if (!packets_.empty()) s.usedBytes = static_cast<size_t>(head_ - packets_.front().offset);
    for (const auto& p : packets_) {
        if (p.track == kVideoTrack && p.keyframe) {
            s.oldestVideoKeyframePts = p.pts;
            break;
        }
    }
    std::copy(std::begin(newestPts_), std::end(newestPts_), s.newestPts);
    s.newestSegment = newestSegment_;
    s.droppedPackets = dropped_;
    s.abortedSnapshots = abortedSnapshots_;
    s.committedBytes = committed_.empty() ? capacity_ : static_cast<size_t>(std::ranges::count(committed_, 1)) * chunk_;
    return s;
}

int64_t ReplayBuffer::newestPts(uint8_t track) const {
    std::scoped_lock lock(mutex_);
    return track < 4 ? newestPts_[track] : 0;
}

void ReplayBuffer::advanceVideoClock(int64_t pts) {
    std::scoped_lock lock(mutex_);
    newestPts_[kVideoTrack] = std::max(newestPts_[kVideoTrack], pts);
}

} // namespace rec
