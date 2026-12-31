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

#include "platform/MSWindowsClipboardWorker.h"

#include "base/EventQueue.h"
#include "common/DataDirectories.h"
#include "inputleap/Clipboard.h"
#include "inputleap/ClipboardFiles.h"
#include "io/filesystem.h"

#include <gtest/gtest.h>

#include <shellapi.h>

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// These tests use the clipboard of the computer that they run on. They paste contents that
// another screen has offered, like an application does, and check that the paste ends: the
// application is frozen until then.

namespace inputleap {

// keeps the requests that the worker makes instead of handling them
class ClipboardWorkerEvents : public EventQueue {
public:
    void add_event(Event&& event) override
    {
        if (event.getType() == EventType::CLIPBOARD_DATA_REQUESTED ||
            event.getType() == EventType::CLIPBOARD_FILE_REQUESTED) {
            std::lock_guard<std::mutex> lock(requests_mutex_);
            if (event.getType() == EventType::CLIPBOARD_DATA_REQUESTED) {
                ++data_requests_;
            }
            else {
                file_requests_.push_back(event.get_data_as<ClipboardFileRequestInfo>());
            }
            requests_cv_.notify_all();
        }
        Event::deleteData(event);
    }

    std::size_t data_requests() const
    {
        std::lock_guard<std::mutex> lock(requests_mutex_);
        return data_requests_;
    }

    std::vector<ClipboardFileRequestInfo> file_requests() const
    {
        std::lock_guard<std::mutex> lock(requests_mutex_);
        return file_requests_;
    }

    bool wait_for_data_requests(std::size_t count)
    {
        std::unique_lock<std::mutex> lock(requests_mutex_);
        return requests_cv_.wait_for(lock, std::chrono::seconds(10),
                                     [&]() { return data_requests_ >= count; });
    }

    bool wait_for_file_requests(std::size_t count)
    {
        std::unique_lock<std::mutex> lock(requests_mutex_);
        return requests_cv_.wait_for(lock, std::chrono::seconds(10),
                                     [&]() { return file_requests_.size() >= count; });
    }

private:
    mutable std::mutex requests_mutex_;
    std::condition_variable requests_cv_;
    std::size_t data_requests_ = 0;
    std::vector<ClipboardFileRequestInfo> file_requests_;
};

// what an application gets from the clipboard
struct ClipboardWorkerPaste {
    bool ok = false;
    std::wstring text;
    std::vector<std::wstring> files;
};

class MSWindowsClipboardWorkerTests : public ::testing::Test {
public:
    MSWindowsClipboardWorkerTests()
    {
        empty_clipboard();
        worker_ = std::make_unique<MSWindowsClipboardWorker>(&events_);
    }

    ~MSWindowsClipboardWorkerTests() override
    {
        // a paste that a failed test left behind has to end first
        worker_->offers_unavailable();
        if (paste_.valid()) {
            paste_.wait();
        }
        empty_clipboard();
        worker_.reset();
    }

    static bool open_clipboard()
    {
        // another program may have it open for a moment
        for (int i = 0; i < 200; ++i) {
            if (OpenClipboard(nullptr)) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    static void empty_clipboard()
    {
        if (open_clipboard()) {
            EmptyClipboard();
            CloseClipboard();
        }
    }

    static ClipboardWorkerPaste paste_now(UINT format)
    {
        ClipboardWorkerPaste result;
        if (!open_clipboard()) {
            return result;
        }
        HANDLE data = GetClipboardData(format);
        if (data != nullptr) {
            result.ok = true;
            if (format == CF_UNICODETEXT) {
                const auto* text = static_cast<const wchar_t*>(GlobalLock(data));
                if (text != nullptr) {
                    result.text = text;
                    GlobalUnlock(data);
                }
            }
            else if (format == CF_HDROP) {
                auto drop = static_cast<HDROP>(data);
                UINT count = DragQueryFileW(drop, 0xffffffffu, nullptr, 0);
                for (UINT i = 0; i < count; ++i) {
                    std::vector<wchar_t> path(DragQueryFileW(drop, i, nullptr, 0) + 1);
                    DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size()));
                    result.files.push_back(path.data());
                }
            }
        }
        CloseClipboard();
        return result;
    }

    // the application is frozen while it pastes, so it needs a thread of its own
    void start_paste(UINT format)
    {
        paste_ = std::async(std::launch::async, [format]() { return paste_now(format); });
    }

    bool paste_ends_within(int seconds)
    {
        return paste_.wait_for(std::chrono::seconds(seconds)) == std::future_status::ready;
    }

    // offers the contents and waits until an application can paste them
    ClipboardOffer offer(const MarshalledClipboardPtr& contents, UINT format)
    {
        ClipboardOffer offer = ClipboardOffer::describe(*contents);
        worker_->offer(offer);
        for (int i = 0; i < 1000 && !IsClipboardFormatAvailable(format); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_TRUE(IsClipboardFormatAvailable(format));

        // the worker keeps the clipboard open until it is ready for a paste
        if (open_clipboard()) {
            CloseClipboard();
        }
        return offer;
    }

    // files of a paste that failed are removed in the background
    static bool received_file_is_removed(const std::string& name)
    {
        for (int i = 0; i < 500; ++i) {
            bool found = false;
            std::error_code ec;
            fs::recursive_directory_iterator it(DataDirectories::profile() / "clipboard", ec);
            for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                found = found || it->path().filename() == name;
            }
            if (!found) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    static MarshalledClipboardPtr contents(IClipboard::EFormat format, const std::string& data)
    {
        Clipboard clipboard;
        clipboard.open(0);
        clipboard.clear();
        clipboard.add(format, data);
        clipboard.close();
        return marshall_clipboard(clipboard);
    }

    static ClipboardFileChunkInfo piece(const ClipboardOffer& offer, std::uint32_t index,
                                        std::uint64_t offset, const std::string& data,
                                        bool complete)
    {
        ClipboardFileChunkInfo chunk;
        chunk.hash = offer.hash;
        chunk.index = index;
        chunk.offset = offset;
        chunk.data = data;
        chunk.complete = complete;
        return chunk;
    }

    ClipboardWorkerEvents events_;
    std::unique_ptr<MSWindowsClipboardWorker> worker_;
    std::future<ClipboardWorkerPaste> paste_;
};

TEST_F(MSWindowsClipboardWorkerTests, paste_gets_the_data_while_the_same_contents_are_offered_again)
{
    auto text = contents(IClipboard::kText, "hello");
    worker_->offers_available();
    auto described = offer(text, CF_UNICODETEXT);

    start_paste(CF_UNICODETEXT);
    ASSERT_TRUE(events_.wait_for_data_requests(1));

    // every copy is offered twice, for the clipboard and for the selection. the worker cannot
    // get to the second offer while the paste waits.
    worker_->offer(described);
    EXPECT_TRUE(worker_->deliver(text));

    ASSERT_TRUE(paste_ends_within(5));
    EXPECT_EQ(paste_.get().text, L"hello");
}

TEST_F(MSWindowsClipboardWorkerTests, paste_ends_when_the_other_screen_has_no_data)
{
    auto text = contents(IClipboard::kText, "hello");
    worker_->offers_available();
    auto described = offer(text, CF_UNICODETEXT);

    // the answer to an earlier paste that has given up already is of no interest anymore
    worker_->offer_unavailable(described);

    start_paste(CF_UNICODETEXT);
    ASSERT_TRUE(events_.wait_for_data_requests(1));
    worker_->offer_unavailable(described);
    ASSERT_TRUE(paste_ends_within(5));
    EXPECT_FALSE(paste_.get().ok);

    // the next paste asks again
    start_paste(CF_UNICODETEXT);
    ASSERT_TRUE(events_.wait_for_data_requests(2));
    EXPECT_TRUE(worker_->deliver(text));
    ASSERT_TRUE(paste_ends_within(5));
    EXPECT_EQ(paste_.get().text, L"hello");
}

TEST_F(MSWindowsClipboardWorkerTests, paste_ends_without_a_connection)
{
    auto text = contents(IClipboard::kText, "hello");
    worker_->offers_available();
    offer(text, CF_UNICODETEXT);

    // the connection is lost while an application waits
    start_paste(CF_UNICODETEXT);
    ASSERT_TRUE(events_.wait_for_data_requests(1));
    worker_->offers_unavailable();
    ASSERT_TRUE(paste_ends_within(5));
    EXPECT_FALSE(paste_.get().ok);

    // there is nobody to ask
    start_paste(CF_UNICODETEXT);
    ASSERT_TRUE(paste_ends_within(5));
    EXPECT_FALSE(paste_.get().ok);
    EXPECT_EQ(events_.data_requests(), 1u);

    // the connection is back
    worker_->offers_available();
    start_paste(CF_UNICODETEXT);
    ASSERT_TRUE(events_.wait_for_data_requests(2));
    EXPECT_TRUE(worker_->deliver(text));
    ASSERT_TRUE(paste_ends_within(5));
    EXPECT_EQ(paste_.get().text, L"hello");
}

TEST_F(MSWindowsClipboardWorkerTests, paste_of_files_ends_without_a_connection)
{
    // the time that a paste may take grows with the size, to more than an hour for this file
    ClipboardFileList::Builder builder;
    ASSERT_TRUE(builder.add_file_size("large.bin", 2ull * 1024 * 1024 * 1024));
    auto list = contents(IClipboard::kFiles, builder.finish_listing());
    worker_->offers_available();
    auto described = offer(list, CF_HDROP);
    EXPECT_TRUE(worker_->deliver(list));

    // the connection is lost while the file arrives
    start_paste(CF_HDROP);
    ASSERT_TRUE(events_.wait_for_file_requests(1));
    worker_->file_chunk(piece(described, 0, 0, "first", false));
    worker_->offers_unavailable();
    ASSERT_TRUE(paste_ends_within(5));
    EXPECT_FALSE(paste_.get().ok);

    // there is nobody to ask
    start_paste(CF_HDROP);
    ASSERT_TRUE(paste_ends_within(5));
    EXPECT_FALSE(paste_.get().ok);
    EXPECT_EQ(events_.file_requests().size(), 1u);

    // the connection is back, but the file is gone
    worker_->offers_available();
    start_paste(CF_HDROP);
    ASSERT_TRUE(events_.wait_for_file_requests(2));
    auto gone = piece(described, 0, 0, "", false);
    gone.unavailable = true;
    worker_->file_chunk(gone);
    ASSERT_TRUE(paste_ends_within(5));
    EXPECT_FALSE(paste_.get().ok);
}

TEST_F(MSWindowsClipboardWorkerTests, paste_of_files_ends_when_they_stop_arriving)
{
    ClipboardFileList::Builder builder;
    ASSERT_TRUE(builder.add_file_size("stalled.bin", 2ull * 1024 * 1024 * 1024));
    auto list = contents(IClipboard::kFiles, builder.finish_listing());
    worker_->offers_available();
    auto described = offer(list, CF_HDROP);
    EXPECT_TRUE(worker_->deliver(list));

    start_paste(CF_HDROP);
    ASSERT_TRUE(events_.wait_for_file_requests(1));
    worker_->file_chunk(piece(described, 0, 0, "first", false));

    // a slow connection is no reason to give up
    EXPECT_FALSE(paste_ends_within(8));
    worker_->file_chunk(piece(described, 0, 5, "second", false));
    EXPECT_FALSE(paste_ends_within(8));

    // Windows ends the paste after 30 seconds by itself, but the worker would still be waiting
    ASSERT_TRUE(paste_ends_within(12));
    EXPECT_FALSE(paste_.get().ok);
    EXPECT_TRUE(received_file_is_removed("stalled.bin"));

    // the next paste starts over, whatever is still on its way from before
    start_paste(CF_HDROP);
    ASSERT_TRUE(events_.wait_for_file_requests(2));
    EXPECT_EQ(events_.file_requests()[1].offset, 0u);
    worker_->file_chunk(piece(described, 0, 11, "late", false));
    worker_->file_chunk(piece(described, 0, 0, "first", false));
    EXPECT_FALSE(paste_ends_within(1));
    worker_->offers_unavailable();
    ASSERT_TRUE(paste_ends_within(5));
}

TEST_F(MSWindowsClipboardWorkerTests, paste_gets_the_files)
{
    ClipboardFileList::Builder builder;
    ASSERT_TRUE(builder.add_file_size("one.txt", 6));
    ASSERT_TRUE(builder.add_file_size("two.txt", 3));
    auto list = contents(IClipboard::kFiles, builder.finish_listing());
    worker_->offers_available();
    auto described = offer(list, CF_HDROP);

    // the list itself is requested first, then one file after the other
    start_paste(CF_HDROP);
    ASSERT_TRUE(events_.wait_for_data_requests(1));
    EXPECT_TRUE(worker_->deliver(list));
    ASSERT_TRUE(events_.wait_for_file_requests(1));
    EXPECT_EQ(events_.file_requests()[0].index, 0u);
    worker_->file_chunk(piece(described, 0, 0, "abc", false));
    worker_->file_chunk(piece(described, 0, 3, "def", true));
    ASSERT_TRUE(events_.wait_for_file_requests(2));
    EXPECT_EQ(events_.file_requests()[1].index, 1u);
    worker_->file_chunk(piece(described, 1, 0, "xyz", true));

    ASSERT_TRUE(paste_ends_within(5));
    auto files = paste_.get().files;
    ASSERT_EQ(files.size(), 2u);
    const std::string expected[] = {"abcdef", "xyz"};
    for (std::size_t i = 0; i < files.size(); ++i) {
        std::ifstream stream;
        open_utf8_path(stream, fs::path(files[i]), std::ios::in | std::ios::binary);
        std::string data{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
        EXPECT_EQ(data, expected[i]);
    }
}

} // namespace inputleap
