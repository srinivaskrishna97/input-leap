/*
 * InputLeap -- mouse and keyboard sharing utility
 *
 * This package is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * found in the file LICENSE that should have accompanied this file.
 *
 * This package is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "inputleap/ClipboardHelperMessages.h"

#include <cstring>

namespace inputleap {

namespace {

void put_le(std::string& out, std::uint64_t value, int bytes)
{
    for (int i = 0; i < bytes; ++i) {
        out.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
    }
}

std::uint64_t get_le(const unsigned char* p, int bytes)
{
    std::uint64_t value = 0;
    for (int i = 0; i < bytes; ++i) {
        value |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    }
    return value;
}

} // namespace

std::string encode_clipboard_capture(std::uint32_t sequence, const std::string& data)
{
    std::string out;
    out.reserve(4 + data.size());
    put_le(out, sequence, 4);
    out.append(data);
    return out;
}

bool decode_clipboard_capture(const void* bytes, std::size_t size, std::uint32_t& sequence,
                              std::string& data)
{
    if (bytes == nullptr || size < 4) {
        return false;
    }
    const auto* p = static_cast<const unsigned char*>(bytes);
    sequence = static_cast<std::uint32_t>(get_le(p, 4));
    data.assign(reinterpret_cast<const char*>(p + 4), size - 4);
    return true;
}

std::string encode_clipboard_file_paths(std::uint32_t sequence,
                                        const std::vector<std::string>& paths)
{
    std::string out;
    put_le(out, sequence, 4);
    for (const std::string& path : paths) {
        put_le(out, path.size(), 4);
        out.append(path);
    }
    return out;
}

bool decode_clipboard_file_paths(const void* bytes, std::size_t size, std::uint32_t& sequence,
                                 std::vector<std::string>& paths)
{
    if (bytes == nullptr || size < 4) {
        return false;
    }
    const auto* p = static_cast<const unsigned char*>(bytes);
    std::vector<std::string> result;
    std::size_t pos = 4;
    while (pos < size) {
        if (size - pos < 4) {
            return false;
        }
        std::size_t length = static_cast<std::size_t>(get_le(p + pos, 4));
        pos += 4;
        if (length > size - pos) {
            return false;
        }
        result.emplace_back(reinterpret_cast<const char*>(p + pos), length);
        pos += length;
    }
    sequence = static_cast<std::uint32_t>(get_le(p, 4));
    paths = std::move(result);
    return true;
}

std::string encode_clipboard_sequence(std::uint32_t sequence)
{
    std::string out;
    put_le(out, sequence, 4);
    return out;
}

bool decode_clipboard_sequence(const void* bytes, std::size_t size, std::uint32_t& sequence)
{
    if (bytes == nullptr || size != 4) {
        return false;
    }
    sequence = static_cast<std::uint32_t>(get_le(static_cast<const unsigned char*>(bytes), 4));
    return true;
}

std::string encode_clipboard_helper_hello(std::uint64_t window, std::uint32_t pid,
                                          std::uint64_t file_window)
{
    std::string out;
    put_le(out, window, 8);
    put_le(out, pid, 4);
    put_le(out, file_window, 8);
    return out;
}

bool decode_clipboard_helper_hello(const void* bytes, std::size_t size, std::uint64_t& window,
                                   std::uint32_t& pid, std::uint64_t& file_window)
{
    if (bytes == nullptr || size != 20) {
        return false;
    }
    const auto* p = static_cast<const unsigned char*>(bytes);
    window = get_le(p, 8);
    pid = static_cast<std::uint32_t>(get_le(p + 8, 4));
    file_window = get_le(p + 12, 8);
    return true;
}

std::string encode_clipboard_helper_offer(std::uint32_t sequence, std::uint64_t hash,
                                          const std::string& contents)
{
    std::string out;
    out.reserve(12 + contents.size());
    put_le(out, sequence, 4);
    put_le(out, hash, 8);
    out.append(contents);
    return out;
}

bool decode_clipboard_helper_offer(const void* bytes, std::size_t size, std::uint32_t& sequence,
                                   std::uint64_t& hash, std::string& contents)
{
    if (bytes == nullptr || size < 12) {
        return false;
    }
    const auto* p = static_cast<const unsigned char*>(bytes);
    sequence = static_cast<std::uint32_t>(get_le(p, 4));
    hash = get_le(p + 4, 8);
    contents.assign(reinterpret_cast<const char*>(p + 12), size - 12);
    return true;
}

std::string encode_clipboard_helper_offer_result(std::uint64_t hash,
                                                 ClipboardHelperOfferResult result)
{
    std::string out;
    put_le(out, hash, 8);
    put_le(out, static_cast<std::uint64_t>(result), 1);
    return out;
}

bool decode_clipboard_helper_offer_result(const void* bytes, std::size_t size,
                                          std::uint64_t& hash, ClipboardHelperOfferResult& result)
{
    if (bytes == nullptr || size != 9) {
        return false;
    }
    const auto* p = static_cast<const unsigned char*>(bytes);
    if (p[8] > static_cast<unsigned char>(ClipboardHelperOfferResult::Failed)) {
        return false;
    }
    hash = get_le(p, 8);
    result = static_cast<ClipboardHelperOfferResult>(p[8]);
    return true;
}

std::string encode_clipboard_file_request(const ClipboardFileRequestInfo& request)
{
    std::string out;
    put_le(out, request.hash, 8);
    put_le(out, request.index, 4);
    put_le(out, request.offset, 8);
    put_le(out, request.length, 4);
    return out;
}

bool decode_clipboard_file_request(const void* bytes, std::size_t size,
                                   ClipboardFileRequestInfo& request)
{
    if (bytes == nullptr || size != 24) {
        return false;
    }
    const auto* p = static_cast<const unsigned char*>(bytes);
    ClipboardFileRequestInfo result;
    result.hash = get_le(p, 8);
    result.index = static_cast<std::uint32_t>(get_le(p + 8, 4));
    result.offset = get_le(p + 12, 8);
    result.length = static_cast<std::uint32_t>(get_le(p + 20, 4));
    if (result.length == 0 || result.length > kClipboardFilePartMaxSize) {
        return false;
    }
    request = result;
    return true;
}

std::string encode_clipboard_file_chunk(const ClipboardFileChunkInfo& chunk)
{
    std::string out;
    out.reserve(21 + chunk.data.size());
    put_le(out, chunk.hash, 8);
    put_le(out, chunk.index, 4);
    put_le(out, chunk.offset, 8);
    put_le(out, (chunk.complete ? 1u : 0u) | (chunk.unavailable ? 2u : 0u) |
                (chunk.lost ? 4u : 0u), 1);
    out.append(chunk.data);
    return out;
}

bool decode_clipboard_file_chunk(const void* bytes, std::size_t size,
                                 ClipboardFileChunkInfo& chunk)
{
    if (bytes == nullptr || size < 21) {
        return false;
    }
    const auto* p = static_cast<const unsigned char*>(bytes);
    chunk.hash = get_le(p, 8);
    chunk.index = static_cast<std::uint32_t>(get_le(p + 8, 4));
    chunk.offset = get_le(p + 12, 8);
    chunk.part = true;
    chunk.complete = (p[20] & 1u) != 0;
    chunk.unavailable = (p[20] & 2u) != 0;
    chunk.lost = (p[20] & 4u) != 0;
    chunk.data.assign(reinterpret_cast<const char*>(p + 21), size - 21);
    return true;
}

std::string encode_clipboard_progress(const ClipboardTransferProgress& progress)
{
    std::string out;
    put_le(out, static_cast<std::uint64_t>(progress.state), 1);
    put_le(out, progress.received, 8);
    put_le(out, progress.total, 8);
    put_le(out, progress.formats, 4);
    return out;
}

bool decode_clipboard_progress(const void* bytes, std::size_t size,
                               ClipboardTransferProgress& progress)
{
    if (bytes == nullptr || size != 21) {
        return false;
    }
    const auto* p = static_cast<const unsigned char*>(bytes);
    if (p[0] > static_cast<unsigned char>(ClipboardTransferProgress::State::Failed)) {
        return false;
    }
    progress.state = static_cast<ClipboardTransferProgress::State>(p[0]);
    progress.received = get_le(p + 1, 8);
    progress.total = get_le(p + 9, 8);
    progress.formats = static_cast<std::uint32_t>(get_le(p + 17, 4));
    return true;
}

} // namespace inputleap
