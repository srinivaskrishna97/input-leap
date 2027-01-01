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

#include <gtest/gtest.h>

namespace inputleap {

TEST(ClipboardHelperMessagesTests, capture_round_trip)
{
    std::string contents("\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00\x02hi", 14);
    std::string encoded = encode_clipboard_capture(0x01020304u, contents);
    ASSERT_EQ(encoded.size(), 4u + contents.size());
    EXPECT_EQ(static_cast<unsigned char>(encoded[0]), 0x04);
    EXPECT_EQ(static_cast<unsigned char>(encoded[3]), 0x01);

    std::uint32_t sequence = 0;
    std::string decoded;
    ASSERT_TRUE(decode_clipboard_capture(encoded.data(), encoded.size(), sequence, decoded));
    EXPECT_EQ(sequence, 0x01020304u);
    EXPECT_EQ(decoded, contents);
}

TEST(ClipboardHelperMessagesTests, capture_may_be_empty_but_not_truncated)
{
    std::string encoded = encode_clipboard_capture(7, "");
    std::uint32_t sequence = 0;
    std::string decoded = "stale";
    ASSERT_TRUE(decode_clipboard_capture(encoded.data(), encoded.size(), sequence, decoded));
    EXPECT_EQ(sequence, 7u);
    EXPECT_TRUE(decoded.empty());

    EXPECT_FALSE(decode_clipboard_capture(encoded.data(), 3, sequence, decoded));
    EXPECT_FALSE(decode_clipboard_capture(nullptr, 4, sequence, decoded));
}

TEST(ClipboardHelperMessagesTests, file_paths_round_trip)
{
    std::vector<std::string> paths = {"C:\\Users\\me\\photo.jpg", "",
                                      "D:\\docs\\r\xc3\xa9sum\xc3\xa9.pdf"};
    std::string encoded = encode_clipboard_file_paths(31, paths);
    std::uint32_t sequence = 0;
    std::vector<std::string> decoded;
    ASSERT_TRUE(decode_clipboard_file_paths(encoded.data(), encoded.size(), sequence, decoded));
    EXPECT_EQ(sequence, 31u);
    EXPECT_EQ(decoded, paths);

    // no paths at all is valid; a truncated list is not
    encoded = encode_clipboard_file_paths(5, {});
    ASSERT_TRUE(decode_clipboard_file_paths(encoded.data(), encoded.size(), sequence, decoded));
    EXPECT_EQ(sequence, 5u);
    EXPECT_TRUE(decoded.empty());
    encoded = encode_clipboard_file_paths(5, {"abc"});
    EXPECT_FALSE(decode_clipboard_file_paths(encoded.data(), encoded.size() - 1, sequence, decoded));
    EXPECT_FALSE(decode_clipboard_file_paths(encoded.data(), 6, sequence, decoded));
    EXPECT_FALSE(decode_clipboard_file_paths(encoded.data(), 3, sequence, decoded));
}

TEST(ClipboardHelperMessagesTests, sequence_round_trip)
{
    std::string encoded = encode_clipboard_sequence(0x0a0b0c0du);
    ASSERT_EQ(encoded.size(), 4u);
    EXPECT_EQ(static_cast<unsigned char>(encoded[0]), 0x0d);
    std::uint32_t sequence = 0;
    ASSERT_TRUE(decode_clipboard_sequence(encoded.data(), encoded.size(), sequence));
    EXPECT_EQ(sequence, 0x0a0b0c0du);

    // exactly four bytes
    EXPECT_FALSE(decode_clipboard_sequence(encoded.data(), 3, sequence));
    std::string longer = encoded + "x";
    EXPECT_FALSE(decode_clipboard_sequence(longer.data(), longer.size(), sequence));
    EXPECT_FALSE(decode_clipboard_sequence(nullptr, 4, sequence));
}

TEST(ClipboardHelperMessagesTests, hello_round_trip)
{
    std::string encoded = encode_clipboard_helper_hello(0x0000123456789abcull, 4242, 0x77);
    ASSERT_EQ(encoded.size(), 20u);
    std::uint64_t window = 0;
    std::uint32_t pid = 0;
    std::uint64_t file_window = 0;
    ASSERT_TRUE(decode_clipboard_helper_hello(encoded.data(), encoded.size(), window, pid,
                                              file_window));
    EXPECT_EQ(window, 0x0000123456789abcull);
    EXPECT_EQ(pid, 4242u);
    EXPECT_EQ(file_window, 0x77u);
    EXPECT_FALSE(decode_clipboard_helper_hello(encoded.data(), 19, window, pid, file_window));
    std::string longer = encoded + "x";
    EXPECT_FALSE(decode_clipboard_helper_hello(longer.data(), longer.size(), window, pid,
                                               file_window));
}

TEST(ClipboardHelperMessagesTests, offer_round_trip)
{
    std::string contents("\x00\x00\x00\x01listing", 11);
    std::string encoded = encode_clipboard_helper_offer(0x01020304u, 0x1122334455667788ull,
                                                        contents);
    ASSERT_EQ(encoded.size(), 12u + contents.size());
    std::uint32_t sequence = 0;
    std::uint64_t hash = 0;
    std::string decoded;
    ASSERT_TRUE(decode_clipboard_helper_offer(encoded.data(), encoded.size(), sequence, hash,
                                              decoded));
    EXPECT_EQ(sequence, 0x01020304u);
    EXPECT_EQ(hash, 0x1122334455667788ull);
    EXPECT_EQ(decoded, contents);
    EXPECT_FALSE(decode_clipboard_helper_offer(encoded.data(), 11, sequence, hash, decoded));
    EXPECT_FALSE(decode_clipboard_helper_offer(nullptr, 20, sequence, hash, decoded));
}

TEST(ClipboardHelperMessagesTests, offer_result_round_trip)
{
    for (auto expected : {ClipboardHelperOfferResult::Placed, ClipboardHelperOfferResult::Outdated,
                          ClipboardHelperOfferResult::Failed}) {
        std::string encoded = encode_clipboard_helper_offer_result(0x1122334455667788ull, expected);
        std::uint64_t hash = 0;
        auto result = ClipboardHelperOfferResult::Placed;
        ASSERT_TRUE(decode_clipboard_helper_offer_result(encoded.data(), encoded.size(), hash,
                                                         result));
        EXPECT_EQ(hash, 0x1122334455667788ull);
        EXPECT_EQ(result, expected);
        EXPECT_FALSE(decode_clipboard_helper_offer_result(encoded.data(), 8, hash, result));
        encoded.back() = 3;
        EXPECT_FALSE(decode_clipboard_helper_offer_result(encoded.data(), encoded.size(), hash,
                                                          result));
    }
}

TEST(ClipboardHelperMessagesTests, file_request_round_trip)
{
    ClipboardFileRequestInfo request;
    request.hash = 0x1122334455667788ull;
    request.index = 9999;
    request.offset = 0x0000000812345678ull;
    request.length = 1048576;
    std::string encoded = encode_clipboard_file_request(request);
    ClipboardFileRequestInfo decoded;
    ASSERT_TRUE(decode_clipboard_file_request(encoded.data(), encoded.size(), decoded));
    EXPECT_EQ(decoded.hash, request.hash);
    EXPECT_EQ(decoded.index, request.index);
    EXPECT_EQ(decoded.offset, request.offset);
    EXPECT_EQ(decoded.length, request.length);
    EXPECT_FALSE(decode_clipboard_file_request(encoded.data(), encoded.size() - 1, decoded));

    // 0 would ask for the whole file, and the other side keeps parts in memory
    for (std::uint32_t length : {0u, kClipboardFilePartMaxSize + 1}) {
        request.length = length;
        encoded = encode_clipboard_file_request(request);
        EXPECT_FALSE(decode_clipboard_file_request(encoded.data(), encoded.size(), decoded));
    }
}

TEST(ClipboardHelperMessagesTests, file_chunk_round_trip)
{
    ClipboardFileChunkInfo chunk;
    chunk.hash = 0x1122334455667788ull;
    chunk.index = 3;
    chunk.offset = 0x0000000812345678ull;
    chunk.data = std::string("a\0b", 3);
    chunk.complete = true;
    std::string encoded = encode_clipboard_file_chunk(chunk);
    ClipboardFileChunkInfo decoded;
    ASSERT_TRUE(decode_clipboard_file_chunk(encoded.data(), encoded.size(), decoded));
    EXPECT_EQ(decoded.hash, chunk.hash);
    EXPECT_EQ(decoded.index, 3u);
    EXPECT_EQ(decoded.offset, chunk.offset);
    EXPECT_EQ(decoded.data, chunk.data);
    EXPECT_TRUE(decoded.part);
    EXPECT_TRUE(decoded.complete);
    EXPECT_FALSE(decoded.unavailable);
    EXPECT_FALSE(decoded.lost);

    chunk.data.clear();
    chunk.complete = false;
    chunk.unavailable = true;
    chunk.lost = true;
    encoded = encode_clipboard_file_chunk(chunk);
    ASSERT_TRUE(decode_clipboard_file_chunk(encoded.data(), encoded.size(), decoded));
    EXPECT_TRUE(decoded.data.empty());
    EXPECT_FALSE(decoded.complete);
    EXPECT_TRUE(decoded.unavailable);
    EXPECT_TRUE(decoded.lost);
    EXPECT_FALSE(decode_clipboard_file_chunk(encoded.data(), encoded.size() - 1, decoded));
}

TEST(ClipboardHelperMessagesTests, progress_round_trip)
{
    ClipboardTransferProgress progress;
    progress.state = ClipboardTransferProgress::State::Failed;
    progress.received = 5000000000ull;
    progress.total = 8274683978ull;
    progress.formats = 0x20;
    std::string encoded = encode_clipboard_progress(progress);
    ClipboardTransferProgress decoded;
    ASSERT_TRUE(decode_clipboard_progress(encoded.data(), encoded.size(), decoded));
    EXPECT_EQ(decoded.state, progress.state);
    EXPECT_EQ(decoded.received, progress.received);
    EXPECT_EQ(decoded.total, progress.total);
    EXPECT_EQ(decoded.formats, progress.formats);
    EXPECT_FALSE(decode_clipboard_progress(encoded.data(), encoded.size() - 1, decoded));
    encoded[0] = 3;
    EXPECT_FALSE(decode_clipboard_progress(encoded.data(), encoded.size(), decoded));
}

} // namespace inputleap
