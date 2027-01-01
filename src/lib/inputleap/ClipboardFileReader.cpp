/*  InputLeap -- mouse and keyboard sharing utility
    Copyright (C) InputLeap contributors

    This package is free software; you can redistribute it and/or
    modify it under the terms of the GNU General Public License
    found in the file LICENSE that should have accompanied this file.

    This package is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "inputleap/ClipboardFileReader.h"

#include "inputleap/protocol_types.h"

#include <algorithm>
#include <cstring>

namespace inputleap {

ClipboardFileReader::ClipboardFileReader(std::uint64_t hash, std::vector<std::uint64_t> sizes,
                                         Requester requester,
                                         const ClipboardFileReaderLimits& limits) :
    hash_{hash},
    sizes_{std::move(sizes)},
    requester_{std::move(requester)},
    limits_(limits),
    last_arrival_{std::chrono::steady_clock::now()}
{
}

std::size_t ClipboardFileReader::part_size(const Key& key) const
{
    const std::uint64_t start = key.second * limits_.part_size;
    const std::uint64_t size = sizes_[key.first];
    if (start >= size) {
        return 0;
    }
    return static_cast<std::size_t>(
        (std::min)(static_cast<std::uint64_t>(limits_.part_size), size - start));
}

bool ClipboardFileReader::first(Key& key) const
{
    key = Key{0, 0};
    return !sizes_.empty() && (part_size(key) != 0 || next(key));
}

bool ClipboardFileReader::next(Key& key) const
{
    // the next part of the file, or the first one of the next file that is not empty
    ++key.second;
    while (key.first < sizes_.size()) {
        if (part_size(key) != 0) {
            return true;
        }
        ++key.first;
        key.second = 0;
    }
    return false;
}

void ClipboardFileReader::request(const Key& key, std::vector<ClipboardFileRequestInfo>& requests)
{
    Part& part = parts_[key];
    part.size = part_size(key);
    part.failed = false;
    part.requested = std::chrono::steady_clock::now();
    part.last_used = ++uses_;
    ++open_parts_;

    ClipboardFileRequestInfo info;
    info.id = kClipboardClipboard;
    info.hash = hash_;
    info.index = key.first;
    info.offset = key.second * limits_.part_size;
    info.length = static_cast<std::uint32_t>(part.size);
    requests.push_back(info);
}

void ClipboardFileReader::request_ahead(Key key, std::vector<ClipboardFileRequestInfo>& requests)
{
    std::size_t ahead = 0;
    std::size_t count = 0;
    do {
        if (parts_.find(key) == parts_.end()) {
            request(key, requests);
        }
        ahead += part_size(key);
        ++count;
    } while (ahead < limits_.read_ahead && count < limits_.open_parts && next(key));
}

void ClipboardFileReader::request_rest(std::vector<ClipboardFileRequestInfo>& requests)
{
    if (!connected_) {
        return;
    }
    // some more whenever a part is complete, rather than thousands at once
    while (fetch_more_ && open_parts_ < limits_.open_parts) {
        if (parts_.find(fetch_next_) == parts_.end()) {
            request(fetch_next_, requests);
        }
        fetch_more_ = next(fetch_next_);
    }
}

void ClipboardFileReader::send(const std::vector<ClipboardFileRequestInfo>& requests)
{
    for (const auto& request : requests) {
        requester_(request);
    }
}

bool ClipboardFileReader::fetch_all()
{
    std::vector<ClipboardFileRequestInfo> requests;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::uint64_t total = 0;
        for (std::uint64_t size : sizes_) {
            if (size > limits_.kept - total) {
                return false;
            }
            total += size;
        }
        fetch_all_ = true;
        fetch_more_ = first(fetch_next_);
        request_rest(requests);
    }
    send(requests);
    return true;
}

bool ClipboardFileReader::has_all() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    Key key;
    for (bool more = first(key); more; more = next(key)) {
        auto part = parts_.find(key);
        if (part == parts_.end() || !part->second.complete()) {
            return false;
        }
    }
    return true;
}

ClipboardFileReader::Result ClipboardFileReader::read(std::uint32_t index, std::uint64_t offset,
                                                      char* buffer, std::size_t size,
                                                      std::size_t& count)
{
    count = 0;
    if (index >= sizes_.size()) {
        return Result::Unavailable;
    }
    if (offset >= sizes_[index]) {
        return Result::Ok;
    }
    size = static_cast<std::size_t>(
        (std::min)(static_cast<std::uint64_t>(size), sizes_[index] - offset));

    std::unique_lock<std::mutex> lock(mutex_);
    while (count < size) {
        const std::uint64_t position = offset + count;
        const Key key{index, position / limits_.part_size};
        const std::size_t begin = static_cast<std::size_t>(position % limits_.part_size);

        std::vector<ClipboardFileRequestInfo> requests;
        auto found = parts_.find(key);
        if (!connected_) {
            if (found == parts_.end() || !found->second.complete()) {
                return Result::Lost;
            }
        }
        else {
            if (found != parts_.end() && found->second.failed) {
                // it did not arrive when it was requested ahead of time, or for another paste,
                // but it may now
                request(key, requests);
            }
            // also when the part is here already, so that the next ones will be as well
            request_ahead(key, requests);
        }
        Part& part = parts_[key];
        ++part.waiting;
        if (!requests.empty()) {
            lock.unlock();
            send(requests);
            lock.lock();
        }

        bool in_time = true;
        while (part.data.size() <= begin && !part.failed && in_time) {
            const auto limit = (std::max)(last_arrival_, part.requested) + limits_.patience;
            if (changed_.wait_until(lock, limit) == std::cv_status::timeout) {
                in_time = std::chrono::steady_clock::now() <
                          (std::max)(last_arrival_, part.requested) + limits_.patience;
            }
        }
        if (!in_time && part.data.size() <= begin && !part.failed) {
            // whoever should send it does not, so don't wait for the others either
            fail_requested(Result::TimedOut);
        }

        --part.waiting;
        if (part.data.size() <= begin) {
            return part.failure;
        }

        const std::size_t available = (std::min)(size - count, part.data.size() - begin);
        std::memcpy(buffer + count, part.data.data() + begin, available);
        count += available;
        part.last_used = ++uses_;
        if (begin + available == part.size) {
            part.consumed = true;
        }
        forget_some();
    }
    return Result::Ok;
}

void ClipboardFileReader::add(const ClipboardFileChunkInfo& chunk)
{
    std::vector<ClipboardFileRequestInfo> requests;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (chunk.hash != hash_ || chunk.index >= sizes_.size()) {
            return;
        }
        if (chunk.unavailable) {
            auto part = parts_.find(Key{chunk.index, chunk.offset / limits_.part_size});
            if (part != parts_.end() && !part->second.complete() && !part->second.failed) {
                part->second.failed = true;
                part->second.failure = chunk.lost ? Result::Lost : Result::Unavailable;
                --open_parts_;
                changed_.notify_all();
            }
            return;
        }

        // what arrives may belong to several parts
        std::size_t used = 0;
        while (used < chunk.data.size()) {
            const std::uint64_t position = chunk.offset + used;
            const std::size_t begin = static_cast<std::size_t>(position % limits_.part_size);
            const std::size_t size = (std::min)(chunk.data.size() - used,
                                                limits_.part_size - begin);
            auto found = parts_.find(Key{chunk.index, position / limits_.part_size});
            // pieces that nobody waits for anymore are ignored, and so are those that came before
            // for an earlier request
            if (found != parts_.end() && !found->second.failed) {
                Part& part = found->second;
                const std::size_t here = part.data.size();
                if (here < part.size && begin <= here && begin + size > here) {
                    const std::size_t end = (std::min)(begin + size, part.size);
                    if (here == 0) {
                        part.data.reserve(part.size);
                    }
                    part.data.append(chunk.data, used + here - begin, end - here);
                    kept_ += end - here;
                    if (part.complete()) {
                        --open_parts_;
                    }
                }
            }
            used += size;
        }
        if (used != 0) {
            last_arrival_ = std::chrono::steady_clock::now();
            forget_some();
            request_rest(requests);
            changed_.notify_all();
        }
    }
    send(requests);
}

void ClipboardFileReader::fail_requested(Result failure)
{
    for (auto part = parts_.begin(); part != parts_.end();) {
        if (part->second.complete() || part->second.failed) {
            ++part;
            continue;
        }
        --open_parts_;
        if (part->second.waiting == 0) {
            part = erase_part(part);
        }
        else {
            part->second.failed = true;
            part->second.failure = failure;
            ++part;
        }
    }
    changed_.notify_all();
}

void ClipboardFileReader::set_connected(bool connected)
{
    std::vector<ClipboardFileRequestInfo> requests;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        connected_ = connected;
        fail_requested(Result::Lost);
        if (connected) {
            // what failed before may work now
            for (auto part = parts_.begin(); part != parts_.end();) {
                if (part->second.failed && part->second.waiting == 0) {
                    part = erase_part(part);
                }
                else {
                    ++part;
                }
            }
            fetch_more_ = fetch_all_ && first(fetch_next_);
            request_rest(requests);
        }
    }
    send(requests);
}

void ClipboardFileReader::forget_some()
{
    // files that are fetched as a whole stay, so that they can be pasted again
    while (!fetch_all_ && kept_ > limits_.kept) {
        // those that have been read go first, then the ones that nobody has used for longest
        auto oldest = parts_.end();
        for (auto part = parts_.begin(); part != parts_.end(); ++part) {
            if (!part->second.complete() || part->second.waiting != 0) {
                continue;
            }
            if (oldest == parts_.end() ||
                (part->second.consumed && !oldest->second.consumed) ||
                (part->second.consumed == oldest->second.consumed &&
                 part->second.last_used < oldest->second.last_used)) {
                oldest = part;
            }
        }
        if (oldest == parts_.end()) {
            return;
        }
        erase_part(oldest);
    }
}

std::map<ClipboardFileReader::Key, ClipboardFileReader::Part>::iterator
ClipboardFileReader::erase_part(std::map<Key, Part>::iterator part)
{
    kept_ -= part->second.data.size();
    return parts_.erase(part);
}

void ClipboardFileReader::begin_use()
{
    std::lock_guard<std::mutex> lock(mutex_);
    ++users_;
}

void ClipboardFileReader::end_use()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (--users_ != 0 || fetch_all_) {
        return;
    }
    // what was requested ahead stays: the next file may be read in a moment
    for (auto part = parts_.begin(); part != parts_.end();) {
        if (part->second.complete() && part->second.consumed && part->second.waiting == 0) {
            part = erase_part(part);
        }
        else {
            ++part;
        }
    }
}

} // namespace inputleap
