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

#pragma once

#include "inputleap/clipboard_types.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace inputleap {

struct ClipboardFileReaderLimits {
    /// The size of the parts that are requested.
    std::size_t part_size = 1024 * 1024;
    /// How much is requested ahead of what has been read, and in how many parts at most.
    std::size_t read_ahead = 8 * 1024 * 1024;
    std::size_t open_parts = 64;
    /// How much is kept in memory. ClipboardFileReader::fetch_all() needs the files to fit.
    std::size_t kept = 32 * 1024 * 1024;
    /// How long to wait while nothing arrives.
    std::chrono::milliseconds patience{15000};
};

/*! Reads files that another screen has put on the clipboard, while they are being pasted.

    The files are requested in parts, see kMsgQClipboardFilePart. Reading blocks until the wanted
    part has arrived. A few parts are requested ahead of what has been read, also those of the
    next files in the list, so that the reader does not have to wait for each one. Files that are
    small together can be fetched before anything reads them, see fetch_all().

    Several pastes can read at the same time, and in any order. What has been read is forgotten
    after a while, and requested again if it is needed again.

    All functions can be called from any thread.
*/
class ClipboardFileReader {
public:
    enum class Result {
        Ok,
        // there is no connection to the screen that has the files
        Lost,
        // the file cannot be read there anymore, e.g. because it has been deleted or changed
        Unavailable,
        // nothing has arrived for a while
        TimedOut,
    };

    /*! Asks the other screen for a part of a file. Must not block, and the answer must not be
        given to add() from within the call. */
    using Requester = std::function<void(const ClipboardFileRequestInfo&)>;

    /*! \p hash identifies the contents that list the files, \p sizes has the size of each entry of
        the list: 0 for directories. */
    ClipboardFileReader(std::uint64_t hash, std::vector<std::uint64_t> sizes, Requester requester,
                        const ClipboardFileReaderLimits& limits = ClipboardFileReaderLimits());

    std::uint64_t hash() const { return hash_; }

    /*! Fetches all files now, and again when the connection is back, provided that they fit into
        memory together. Returns false otherwise. */
    bool fetch_all();

    /// Whether all files are in memory, so that reading them does not have to wait.
    bool has_all() const;

    /*! Reads up to \p size bytes of a file from \p offset on. \p count returns how many; there
        are fewer only at the end of the file, or if the result is not Ok. */
    Result read(std::uint32_t index, std::uint64_t offset, char* buffer, std::size_t size,
                std::size_t& count);

    /// A piece of a file that was requested has arrived, or the news that it won't.
    void add(const ClipboardFileChunkInfo& chunk);

    /*! Tells whether there is a connection to the screen that has the files. Without one, reading
        fails right away. Being told so again means that there is a new connection: what was
        requested on the old one won't arrive. */
    void set_connected(bool connected);

    /*! Called when a paste starts and stops reading. After the last one, what has been read is
        dropped. */
    void begin_use();
    void end_use();

private:
    // a part of a file: its index in the list and which of its parts it is
    using Key = std::pair<std::uint32_t, std::uint64_t>;

    struct Part {
        // the size of the part, and what has arrived of it
        std::size_t size = 0;
        std::string data;
        bool failed = false;
        Result failure = Result::Ok;
        // how many threads wait for it
        int waiting = 0;
        // whether it has been read to its end
        bool consumed = false;
        std::chrono::steady_clock::time_point requested;
        std::uint64_t last_used = 0;

        bool complete() const { return data.size() == size; }
    };

    // note -- mutex_ must be locked for all of these
    std::size_t part_size(const Key& key) const;
    bool first(Key& key) const;
    bool next(Key& key) const;
    void request(const Key& key, std::vector<ClipboardFileRequestInfo>& requests);
    void request_ahead(Key key, std::vector<ClipboardFileRequestInfo>& requests);
    void request_rest(std::vector<ClipboardFileRequestInfo>& requests);
    void fail_requested(Result failure);
    void forget_some();
    std::map<Key, Part>::iterator erase_part(std::map<Key, Part>::iterator part);

    void send(const std::vector<ClipboardFileRequestInfo>& requests);

    const std::uint64_t hash_;
    const std::vector<std::uint64_t> sizes_;
    const Requester requester_;
    const ClipboardFileReaderLimits limits_;

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::map<Key, Part> parts_;
    std::size_t open_parts_ = 0;        // requested and not complete
    std::size_t kept_ = 0;              // bytes in parts_
    std::uint64_t uses_ = 0;            // counts up, for Part::last_used
    std::chrono::steady_clock::time_point last_arrival_;
    bool connected_ = true;
    int users_ = 0;

    // whether all files are to be fetched, and the first part that has not been looked at for that
    bool fetch_all_ = false;
    bool fetch_more_ = false;
    Key fetch_next_;
};

} // namespace inputleap
