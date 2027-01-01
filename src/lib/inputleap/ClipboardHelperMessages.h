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

#pragma once

#include "inputleap/clipboard_types.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace inputleap {

/*! Messages between the core and its clipboard helper on Windows.

    On Windows, a server or client that the service started runs with high privileges, and
    Windows withholds clipboard contents that applications hand over on request from such a
    process. The core therefore starts a helper program as the user, which captures the
    clipboard and sends the contents to the core.

    The helper also puts the files of other screens on the clipboard. They are not here yet, so it
    gives their contents to the application that pastes them while the application reads them, which
    Windows only lets a program do that runs as the same user. It gets the contents from the core,
    which gets them from the other screens.

    The messages are sent with WM_COPYDATA; the identifiers below go in dwData and the payloads
    encoded here in lpData. Both sides have a second window, with a thread of its own, for the
    contents of files, so that these messages don't wait for anything else.
*/
//@{

/// helper -> core: the helper has started. Payload: its windows and process, see encode_clipboard_helper_hello().
constexpr std::uint32_t kClipboardHelperHelloMagic = 0x494C4348;   // "ILCH"
/// core -> helper: capture the clipboard now. The only message that is posted, under this number
/// (WM_APP + 100), and not sent with WM_COPYDATA: the helper may be sending a capture to the core at
/// the same moment, and each of them would wait for the other one.
constexpr std::uint32_t kClipboardHelperRequestMessage = 0x8064;
/// helper -> core: the captured contents. Payload: see encode_clipboard_capture().
constexpr std::uint32_t kClipboardHelperCaptureMagic = 0x494C4343; // "ILCC"
/// helper -> core, in answer to a request: the clipboard holds InputLeap's own contents, so there
/// is nothing to capture. Payload: the clipboard sequence number, see encode_clipboard_sequence().
constexpr std::uint32_t kClipboardHelperOwnedMagic = 0x494C434F;   // "ILCO"
/// helper -> core, before a capture that lists files: where the files are on this computer.
/// Payload: see encode_clipboard_file_paths().
constexpr std::uint32_t kClipboardHelperPathsMagic = 0x494C4350;   // "ILCP"
/// core -> helper (file window): put the files of another screen on the clipboard. Payload: see
/// encode_clipboard_helper_offer().
constexpr std::uint32_t kClipboardHelperOfferMagic = 0x494C4346;   // "ILCF"
/// helper -> core: the answer to an offer. Payload: see encode_clipboard_helper_offer_result().
constexpr std::uint32_t kClipboardHelperOfferResultMagic = 0x494C4341; // "ILCA"
/// helper -> core (file window): a part of a file is needed. Payload: see
/// encode_clipboard_file_request().
constexpr std::uint32_t kClipboardHelperFileRequestMagic = 0x494C4351; // "ILCQ"
/// core -> helper (file window): a piece of a file. Payload: see encode_clipboard_file_chunk().
constexpr std::uint32_t kClipboardHelperFileChunkMagic = 0x494C4344;   // "ILCD"
/// core -> helper (file window): whether there is a connection to the other screens. Payload: a
/// byte, 0 or 1.
constexpr std::uint32_t kClipboardHelperConnectedMagic = 0x494C434E;   // "ILCN"
/// helper -> core (file window): the progress of files that an application waits for. Payload: see
/// encode_clipboard_progress().
constexpr std::uint32_t kClipboardHelperProgressMagic = 0x494C4353;    // "ILCS"
/// helper -> core (file window): a line for the log, as the helper has none. Payload: the level
/// (1 byte) and the text.
constexpr std::uint32_t kClipboardHelperLogMagic = 0x494C434C;         // "ILCL"

/// The clipboard sequence number (4 bytes, little endian) followed by the marshalled contents.
std::string encode_clipboard_capture(std::uint32_t sequence, const std::string& data);
bool decode_clipboard_capture(const void* bytes, std::size_t size, std::uint32_t& sequence,
                              std::string& data);

/*! The clipboard sequence number (4 bytes, little endian) and, per entry of the file list in
    order, a 4-byte length and the UTF-8 path of the file on this computer; directories have an
    empty path. */
std::string encode_clipboard_file_paths(std::uint32_t sequence,
                                        const std::vector<std::string>& paths);
bool decode_clipboard_file_paths(const void* bytes, std::size_t size, std::uint32_t& sequence,
                                 std::vector<std::string>& paths);

/// A clipboard sequence number: 4 bytes, little endian.
std::string encode_clipboard_sequence(std::uint32_t sequence);
bool decode_clipboard_sequence(const void* bytes, std::size_t size, std::uint32_t& sequence);

/// The helper's window handle (8 bytes), process id (4 bytes) and the handle of its window for
/// files (8 bytes), little endian.
std::string encode_clipboard_helper_hello(std::uint64_t window, std::uint32_t pid,
                                          std::uint64_t file_window);
bool decode_clipboard_helper_hello(const void* bytes, std::size_t size, std::uint64_t& window,
                                   std::uint32_t& pid, std::uint64_t& file_window);

/*! The clipboard sequence number that the offer is meant for (4 bytes), the hash that identifies the
    contents (8 bytes), little endian, and the marshalled contents, which list the files. */
std::string encode_clipboard_helper_offer(std::uint32_t sequence, std::uint64_t hash,
                                          const std::string& contents);
bool decode_clipboard_helper_offer(const void* bytes, std::size_t size, std::uint32_t& sequence,
                                   std::uint64_t& hash, std::string& contents);

/// What became of an offer.
enum class ClipboardHelperOfferResult : std::uint8_t {
    /// the files are on the clipboard
    Placed = 0,
    /// the clipboard has changed since the offer was made, so it was left alone
    Outdated = 1,
    /// the files cannot be put on the clipboard this way
    Failed = 2,
};

/// The hash of the offer (8 bytes, little endian) and the result (1 byte).
std::string encode_clipboard_helper_offer_result(std::uint64_t hash,
                                                 ClipboardHelperOfferResult result);
bool decode_clipboard_helper_offer_result(const void* bytes, std::size_t size,
                                          std::uint64_t& hash, ClipboardHelperOfferResult& result);

/// The hash (8 bytes), index (4 bytes), offset (8 bytes) and length (4 bytes), little endian.
std::string encode_clipboard_file_request(const ClipboardFileRequestInfo& request);
bool decode_clipboard_file_request(const void* bytes, std::size_t size,
                                   ClipboardFileRequestInfo& request);

/*! The hash (8 bytes), index (4 bytes) and offset (8 bytes), little endian, a byte with a bit each
    for complete, unavailable and lost, and the data. The piece is always one of a part of a file. */
std::string encode_clipboard_file_chunk(const ClipboardFileChunkInfo& chunk);
bool decode_clipboard_file_chunk(const void* bytes, std::size_t size,
                                 ClipboardFileChunkInfo& chunk);

/// The state (1 byte), the bytes received and in total (8 bytes each), and the formats (4 bytes),
/// little endian.
std::string encode_clipboard_progress(const ClipboardTransferProgress& progress);
bool decode_clipboard_progress(const void* bytes, std::size_t size,
                               ClipboardTransferProgress& progress);

//@}

} // namespace inputleap
