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
#include "platform/MSWindowsClipboard.h"
#include "platform/MSWindowsLocalPeer.h"

#include <gtest/gtest.h>

#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// These tests use the clipboard of the computer that they run on. They paste contents that
// another screen has offered, like an application does, and check that the paste ends: the
// application is frozen until then. Others start the clipboard helper next to this program and check
// that files are fetched when they are pasted, and not before.

namespace inputleap {

// keeps the requests that the worker makes instead of handling them
class ClipboardWorkerEvents : public EventQueue {
public:
    void add_event(Event&& event) override
    {
        if (event.getType() == EventType::CLIPBOARD_DATA_REQUESTED ||
            event.getType() == EventType::CLIPBOARD_FILE_REQUESTED ||
            event.getType() == EventType::CLIPBOARD_TRANSFER_PROGRESS) {
            std::lock_guard<std::mutex> lock(requests_mutex_);
            if (event.getType() == EventType::CLIPBOARD_DATA_REQUESTED) {
                ++data_requests_;
            }
            else if (event.getType() == EventType::CLIPBOARD_FILE_REQUESTED) {
                file_requests_.push_back(event.get_data_as<ClipboardFileRequestInfo>());
            }
            else {
                progress_ = event.get_data_as<ClipboardTransferProgressInfo>().progress;
            }
            requests_cv_.notify_all();
        }
        Event::deleteData(event);
    }

    ClipboardTransferProgress progress() const
    {
        std::lock_guard<std::mutex> lock(requests_mutex_);
        return progress_;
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

    bool wait_for_file_requests(std::size_t count,
                                std::chrono::milliseconds limit = std::chrono::seconds(10))
    {
        std::unique_lock<std::mutex> lock(requests_mutex_);
        return requests_cv_.wait_for(lock, limit,
                                     [&]() { return file_requests_.size() >= count; });
    }

private:
    mutable std::mutex requests_mutex_;
    std::condition_variable requests_cv_;
    std::size_t data_requests_ = 0;
    std::vector<ClipboardFileRequestInfo> file_requests_;
    ClipboardTransferProgress progress_;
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

    static std::string contents_of(const std::wstring& path)
    {
        std::ifstream stream;
        open_utf8_path(stream, fs::path(path), std::ios::in | std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(stream),
                           std::istreambuf_iterator<char>());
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

TEST_F(MSWindowsClipboardWorkerTests, its_own_changes_are_not_taken_for_those_of_others)
{
    auto wait_until = [](const std::function<bool()>& condition) {
        for (int i = 0; i < 1000 && !condition(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return condition();
    };
    EXPECT_FALSE(worker_->clipboard_is_ours());
    worker_->clear();
    ASSERT_TRUE(wait_until([this]() { return worker_->clipboard_is_ours(); }));

    // somebody looks all the time, so also in the middle of a change
    std::atomic<bool> stop{false};
    int unmarked = 0;
    int mistakes = 0;
    std::thread observer([&]() {
        while (!stop) {
            unmarked += MSWindowsClipboard::is_owned_by_us() ? 0 : 1;
            mistakes += worker_->clipboard_is_ours() ? 0 : 1;
        }
    });
    for (int i = 0; i < 300; ++i) {
        worker_->clear();
        worker_->apply(contents(IClipboard::kText, std::to_string(i)));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(wait_until([]() { return paste_now(CF_UNICODETEXT).text == L"299"; }));
    stop = true;
    observer.join();
    EXPECT_GT(unmarked, 0);
    EXPECT_EQ(mistakes, 0);

    // but those of others are noticed
    empty_clipboard();
    EXPECT_FALSE(worker_->clipboard_is_ours());
}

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
    EXPECT_EQ(contents_of(files[0]), "abcdef");
    EXPECT_EQ(contents_of(files[1]), "xyz");
}

// The screen that has the files. It sends the parts that are requested of it, on a thread of its
// own, like the network does.
class ClipboardFilePartSender {
public:
    ClipboardFilePartSender(ClipboardWorkerEvents& events, MSWindowsClipboardWorker& worker)
    {
        thread_ = std::thread([this, &events, &worker]() {
            std::size_t answered = 0;
            while (!stop_) {
                if (!events.wait_for_file_requests(answered + 1, std::chrono::milliseconds(50))) {
                    continue;
                }
                const ClipboardFileRequestInfo request = events.file_requests()[answered];
                ++answered;
                ClipboardFileChunkInfo chunk;
                chunk.hash = request.hash;
                chunk.index = request.index;
                chunk.part = true;
                const std::uint64_t end = request.offset + request.length;
                for (std::uint64_t at = request.offset; at < end && !stop_;) {
                    const std::uint64_t size = (std::min)(end - at, std::uint64_t{32 * 1024});
                    chunk.offset = at;
                    chunk.data = contents(request.index, at, static_cast<std::size_t>(size));
                    at += size;
                    chunk.complete = at == end;
                    worker.file_chunk(chunk);
                }
            }
        });
    }

    ~ClipboardFilePartSender()
    {
        stop_ = true;
        thread_.join();
    }

    /// What a file has in some place.
    static std::string contents(std::uint32_t index, std::uint64_t offset, std::size_t size)
    {
        std::string result(size, '\0');
        for (std::size_t i = 0; i < size; ++i) {
            const std::uint64_t at = offset + i;
            result[i] = static_cast<char>((at * 31 + (at >> 12) * 7 + index) & 0xff);
        }
        return result;
    }

private:
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

// what an application gets that reads an offered file piece by piece
struct ClipboardFileRead {
    HRESULT result = E_FAIL;
    std::string data;
};

// An application that copies text. Windows wants a window with a thread for that.
class CopyingApplication {
public:
    CopyingApplication()
    {
        auto created = std::make_shared<std::promise<HWND>>();
        auto window = created->get_future();
        thread_ = std::thread([this, created]() {
            HWND hwnd = CreateWindowExW(0, L"Static", L"application", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                        nullptr, GetModuleHandleW(nullptr), nullptr);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&procedure));
            created->set_value(hwnd);
            MSG msg;
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                DispatchMessageW(&msg);
            }
            DestroyWindow(hwnd);
        });
        window_ = window.get();
    }

    ~CopyingApplication()
    {
        hand_over();
        PostMessageW(window_, kMsgEnd, 0, 0);
        thread_.join();
    }

    /// Opens the clipboard and keeps it open.
    bool open() { return SendMessageW(window_, kMsgOpen, 0, 0) != 0; }
    /// Puts text on the clipboard, but does not hand it over before hand_over() is called.
    bool promise_text() { return SendMessageW(window_, kMsgPromise, 0, 0) != 0; }
    bool put_text() { return SendMessageW(window_, kMsgPut, 0, 0) != 0; }
    void close() { SendMessageW(window_, kMsgClose, 0, 0); }

    /// Waits until somebody wants the text.
    bool wait_until_asked()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(10), [this]() { return asked_; });
    }

    void hand_over()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ready_ = true;
        changed_.notify_all();
    }

private:
    static const UINT kMsgEnd = WM_APP + 1;
    static const UINT kMsgOpen = WM_APP + 2;
    static const UINT kMsgPromise = WM_APP + 3;
    static const UINT kMsgPut = WM_APP + 4;
    static const UINT kMsgClose = WM_APP + 5;

    static bool set_text()
    {
        const wchar_t text[] = L"copied here";
        HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE, sizeof(text));
        if (global == nullptr) {
            return false;
        }
        std::memcpy(GlobalLock(global), text, sizeof(text));
        GlobalUnlock(global);
        return SetClipboardData(CF_UNICODETEXT, global) != nullptr;
    }

    static LRESULT CALLBACK procedure(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
    {
        auto* self = reinterpret_cast<CopyingApplication*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (msg) {
        case kMsgEnd:
            PostQuitMessage(0);
            return 0;
        case kMsgOpen:
            for (int i = 0; i < 200; ++i) {
                if (OpenClipboard(hwnd)) {
                    return TRUE;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return FALSE;
        case kMsgPromise:
            EmptyClipboard();
            SetClipboardData(CF_UNICODETEXT, nullptr);
            return TRUE;
        case kMsgPut:
            EmptyClipboard();
            return set_text() ? TRUE : FALSE;
        case kMsgClose:
            CloseClipboard();
            return 0;
        case WM_RENDERFORMAT: {
            std::unique_lock<std::mutex> lock(self->mutex_);
            self->asked_ = true;
            self->changed_.notify_all();
            self->changed_.wait_for(lock, std::chrono::seconds(25),
                                    [self]() { return self->ready_; });
            set_text();
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }
    }

    HWND window_ = nullptr;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool asked_ = false;
    bool ready_ = false;
};

class MSWindowsClipboardHelperTests : public MSWindowsClipboardWorkerTests {
public:
    MSWindowsClipboardHelperTests()
    {
        worker_.reset();
        worker_ = std::make_unique<MSWindowsClipboardWorker>(&events_, &start_program);
        // a new program may be looked at for a while before Windows starts it
        for (int i = 0; i < 1500 && !helper_has_window(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_TRUE(helper_has_window());
        worker_->offers_available();
    }

    static bool helper_has_window()
    {
        return FindWindowExW(HWND_MESSAGE, nullptr, L"InputLeapClipboardHelperFiles", nullptr) !=
               nullptr;
    }

    // in place of the service, which starts the helper as the user who has signed in
    static void* start_program(const std::string& command_line)
    {
        std::wstring command = fs::u8path(command_line).wstring();
        STARTUPINFOW startup = {};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process = {};
        if (!CreateProcessW(nullptr, &command[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                            &startup, &process)) {
            ADD_FAILURE() << "cannot start " << command_line << ", error " << GetLastError();
            return nullptr;
        }
        CloseHandle(process.hThread);
        return process.hProcess;
    }

    static MarshalledClipboardPtr list_of_files(const std::vector<std::uint64_t>& sizes)
    {
        ClipboardFileList::Builder builder;
        for (std::size_t i = 0; i < sizes.size(); ++i) {
            EXPECT_TRUE(builder.add_file_size("file" + std::to_string(i) + ".bin", sizes[i]));
        }
        return contents(IClipboard::kFiles, builder.finish_listing());
    }

    static ClipboardOffer describe(const MarshalledClipboardPtr& list)
    {
        ClipboardOffer offer = ClipboardOffer::describe(*list);
        offer.file_parts = true;
        return offer;
    }

    static UINT descriptors_format()
    {
        return RegisterClipboardFormatW(L"FileGroupDescriptorW");
    }

    static bool format_arrives(UINT format, int seconds = 10)
    {
        for (int i = 0; i < seconds * 100; ++i) {
            if (IsClipboardFormatAvailable(format)) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    // offers files and waits until they are on the clipboard
    ClipboardOffer offer_files(const MarshalledClipboardPtr& list)
    {
        ClipboardOffer offer = describe(list);
        worker_->offer(offer);
        EXPECT_TRUE(worker_->deliver(list));
        EXPECT_TRUE(format_arrives(descriptors_format()));
        return offer;
    }

    // reads a file from the clipboard, like Explorer does while it pastes it
    static ClipboardFileRead read_file_now(LONG index, std::size_t size,
                                           const std::function<void()>& after_first_block = nullptr)
    {
        ClipboardFileRead read;
        OleInitialize(nullptr);
        IDataObject* object = nullptr;
        for (int i = 0; i < 200 && object == nullptr; ++i) {
            read.result = OleGetClipboard(&object);
            if (FAILED(read.result)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        if (object != nullptr) {
            FORMATETC format = {};
            format.cfFormat = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"FileContents"));
            format.dwAspect = DVASPECT_CONTENT;
            format.lindex = index;
            format.tymed = TYMED_ISTREAM;
            STGMEDIUM medium = {};
            read.result = object->GetData(&format, &medium);
            if (SUCCEEDED(read.result)) {
                std::vector<char> buffer(256 * 1024);
                while (read.data.size() < size) {
                    ULONG count = 0;
                    const std::size_t wanted = (std::min)(buffer.size(), size - read.data.size());
                    read.result = medium.pstm->Read(buffer.data(), static_cast<ULONG>(wanted),
                                                    &count);
                    if (FAILED(read.result) || count == 0) {
                        break;
                    }
                    if (read.data.empty() && after_first_block) {
                        after_first_block();
                    }
                    read.data.append(buffer.data(), count);
                }
                ReleaseStgMedium(&medium);
            }
            object->Release();
        }
        OleUninitialize();
        return read;
    }

    void start_reading(LONG index, std::size_t size,
                       const std::function<void()>& after_first_block = nullptr)
    {
        reading_ = std::async(std::launch::async, [index, size, after_first_block]() {
            return read_file_now(index, size, after_first_block);
        });
    }

    bool reading_ends_within(int seconds)
    {
        return reading_.wait_for(std::chrono::seconds(seconds)) == std::future_status::ready;
    }

    std::uint64_t requested_bytes() const
    {
        std::uint64_t total = 0;
        for (const auto& request : events_.file_requests()) {
            total += request.length;
        }
        return total;
    }

    std::future<ClipboardFileRead> reading_;
};

TEST_F(MSWindowsClipboardHelperTests, large_files_are_fetched_when_they_are_pasted)
{
    const std::uint64_t kLarge = 5ull * 1024 * 1024 * 1024;
    offer_files(list_of_files({kLarge, 10}));

    // Explorer looks at the clipboard whenever it changes, and nothing may be fetched for that
    EXPECT_FALSE(events_.wait_for_file_requests(1, std::chrono::seconds(2)));
    EXPECT_TRUE(IsClipboardFormatAvailable(CF_HDROP));
    EXPECT_TRUE(IsClipboardFormatAvailable(RegisterClipboardFormatW(L"InputLeapOwnership")));

    // somebody pastes, but cancels it after a while
    ClipboardFilePartSender sender(events_, *worker_);
    const std::size_t kRead = 30 * 1024 * 1024 + 11;
    start_reading(0, kRead);
    ASSERT_TRUE(reading_ends_within(30));
    auto read = reading_.get();
    EXPECT_EQ(read.result, S_OK);
    ASSERT_EQ(read.data.size(), kRead);
    EXPECT_TRUE(read.data == ClipboardFilePartSender::contents(0, 0, kRead));

    // only a little more than what was read has been requested
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_GE(requested_bytes(), kRead);
    EXPECT_LE(requested_bytes(), kRead + 16 * 1024 * 1024);
    for (const auto& request : events_.file_requests()) {
        EXPECT_NE(request.length, 0u);
    }
}

TEST_F(MSWindowsClipboardHelperTests, small_files_are_fetched_at_once)
{
    // so that they can be pasted without a delay
    const std::vector<std::uint64_t> sizes = {3 * 1024 * 1024 + 7, 0, 100};
    offer_files(list_of_files(sizes));
    ASSERT_TRUE(events_.wait_for_file_requests(1));
    {
        ClipboardFilePartSender sender(events_, *worker_);
        for (int i = 0; i < 500 && requested_bytes() < sizes[0] + sizes[2]; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_EQ(requested_bytes(), sizes[0] + sizes[2]);
        // the last ones are still on their way
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    // they are here even if the other computer is not anymore
    worker_->offers_unavailable();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    for (std::uint32_t i = 0; i < sizes.size(); ++i) {
        start_reading(static_cast<LONG>(i), static_cast<std::size_t>(sizes[i]) + 1);
        ASSERT_TRUE(reading_ends_within(10));
        auto read = reading_.get();
        EXPECT_EQ(read.result, S_OK);
        EXPECT_TRUE(read.data == ClipboardFilePartSender::contents(
                                     i, 0, static_cast<std::size_t>(sizes[i])));
    }
    EXPECT_EQ(requested_bytes(), sizes[0] + sizes[2]);
}

TEST_F(MSWindowsClipboardHelperTests, pasting_ends_without_a_connection)
{
    offer_files(list_of_files({5ull * 1024 * 1024 * 1024}));
    start_reading(0, 1000);
    ASSERT_TRUE(events_.wait_for_file_requests(1));
    EXPECT_FALSE(reading_ends_within(1));
    worker_->offers_unavailable();
    ASSERT_TRUE(reading_ends_within(5));
    EXPECT_EQ(reading_.get().result, HRESULT_FROM_WIN32(ERROR_NETNAME_DELETED));

    // the connection is back
    worker_->offers_available();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    ClipboardFilePartSender sender(events_, *worker_);
    start_reading(0, 1000);
    ASSERT_TRUE(reading_ends_within(10));
    auto read = reading_.get();
    EXPECT_EQ(read.result, S_OK);
    EXPECT_TRUE(read.data == ClipboardFilePartSender::contents(0, 0, 1000));
}

TEST_F(MSWindowsClipboardHelperTests, other_programs_get_files_on_this_computer)
{
    // larger than what is fetched ahead of a paste
    const std::uint64_t kSize = 40 * 1024 * 1024;
    offer_files(list_of_files({kSize, 100}));
    EXPECT_FALSE(events_.wait_for_file_requests(1, std::chrono::seconds(1)));

    ClipboardFilePartSender sender(events_, *worker_);
    start_paste(CF_HDROP);
    ASSERT_TRUE(paste_ends_within(40));
    auto files = paste_.get().files;
    ASSERT_EQ(files.size(), 2u);
    EXPECT_TRUE(contents_of(files[0]) ==
                ClipboardFilePartSender::contents(0, 0, static_cast<std::size_t>(kSize)));
    EXPECT_TRUE(contents_of(files[1]) == ClipboardFilePartSender::contents(1, 0, 100));

    // the application cannot show how far it is, so InputLeap does
    for (int i = 0; i < 500 &&
                    events_.progress().state != ClipboardTransferProgress::State::Completed; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(events_.progress().state, ClipboardTransferProgress::State::Completed);
    EXPECT_EQ(events_.progress().total, kSize + 100);
}

TEST_F(MSWindowsClipboardHelperTests, the_list_is_requested_if_it_does_not_come)
{
    auto list = list_of_files({5ull * 1024 * 1024 * 1024});
    worker_->offer(describe(list));
    ASSERT_TRUE(events_.wait_for_data_requests(1));
    EXPECT_FALSE(IsClipboardFormatAvailable(descriptors_format()));
    EXPECT_TRUE(worker_->deliver(list));
    EXPECT_TRUE(format_arrives(descriptors_format()));
    EXPECT_EQ(events_.data_requests(), 1u);
}

TEST_F(MSWindowsClipboardHelperTests, the_same_files_are_put_on_the_clipboard_once)
{
    // every copy is offered twice, for the clipboard and for the selection
    auto list = list_of_files({5ull * 1024 * 1024 * 1024});
    auto offer = offer_files(list);
    // others may look at the clipboard, which counts as a change if they are the first
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const DWORD sequence = GetClipboardSequenceNumber();
    worker_->offer(offer);
    worker_->deliver(list);
    std::this_thread::sleep_for(std::chrono::seconds(1));
    EXPECT_EQ(GetClipboardSequenceNumber(), sequence);

    // but again after something else was copied here
    ASSERT_TRUE(open_clipboard());
    EmptyClipboard();
    CloseClipboard();
    EXPECT_FALSE(IsClipboardFormatAvailable(descriptors_format()));
    worker_->offer(offer);
    EXPECT_TRUE(worker_->deliver(list));
    EXPECT_TRUE(format_arrives(descriptors_format()));
}

TEST_F(MSWindowsClipboardHelperTests, something_copied_here_meanwhile_stays)
{
    // as long as another program has the clipboard open, the helper has to wait
    CopyingApplication application;
    ASSERT_TRUE(application.open());
    auto list = list_of_files({5ull * 1024 * 1024 * 1024});
    worker_->offer(describe(list));
    EXPECT_TRUE(worker_->deliver(list));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_TRUE(application.put_text());
    // the screen notices that and tells the worker
    worker_->discard_updates();
    application.close();

    EXPECT_FALSE(format_arrives(descriptors_format(), 2));
    start_paste(CF_UNICODETEXT);
    ASSERT_TRUE(paste_ends_within(5));
    EXPECT_EQ(paste_.get().text, L"copied here");
}

TEST_F(MSWindowsClipboardHelperTests, pasting_goes_on_after_something_else_was_copied)
{
    offer_files(list_of_files({5ull * 1024 * 1024 * 1024}));
    ClipboardFilePartSender sender(events_, *worker_);

    // the helper looks at what is copied, and waits for it if the other program is slow. the files
    // have to be read all the same.
    CopyingApplication application;
    std::atomic<bool> asked{false};
    const std::size_t kRead = 20 * 1024 * 1024;
    start_reading(0, kRead, [&application, &asked]() {
        application.open();
        application.promise_text();
        application.close();
        asked = application.wait_until_asked();
    });
    ASSERT_TRUE(reading_ends_within(20));
    EXPECT_TRUE(asked);
    auto read = reading_.get();
    EXPECT_EQ(read.result, S_OK);
    EXPECT_TRUE(read.data == ClipboardFilePartSender::contents(0, 0, kRead));
    EXPECT_FALSE(IsClipboardFormatAvailable(descriptors_format()));
}

TEST_F(MSWindowsClipboardHelperTests, files_of_an_older_version_take_the_old_way)
{
    // it cannot send parts of files
    auto list = list_of_files({6});
    auto described = offer(list, CF_HDROP);
    EXPECT_TRUE(worker_->deliver(list));
    EXPECT_FALSE(IsClipboardFormatAvailable(descriptors_format()));
    start_paste(CF_HDROP);
    ASSERT_TRUE(events_.wait_for_file_requests(1));
    EXPECT_EQ(events_.file_requests()[0].length, 0u);
    worker_->file_chunk(piece(described, 0, 0, "abcdef", true));
    ASSERT_TRUE(paste_ends_within(5));
    auto files = paste_.get().files;
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(contents_of(files[0]), "abcdef");
}

TEST_F(MSWindowsClipboardHelperTests, something_copied_here_is_captured_without_delay)
{
    // the worker asks the helper for a capture just when the helper sends it
    CopyingApplication application;
    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(application.open());
        ASSERT_TRUE(application.put_text());
        application.close();
        const auto begin = std::chrono::steady_clock::now();
        worker_->request_capture();
        auto waited = std::chrono::steady_clock::duration::zero();
        while (!worker_->current_snapshot() && waited < std::chrono::seconds(5)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            waited = std::chrono::steady_clock::now() - begin;
        }
        ASSERT_TRUE(worker_->current_snapshot());
        EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(waited).count(), 800);
    }
}

TEST(MSWindowsClipboardHelperProgramTests, ends_without_the_core)
{
    // in place of the window of a core, which then disappears because the core is killed
    HWND core = CreateWindowExW(0, L"Static", L"core", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                nullptr, nullptr);
    ASSERT_NE(core, nullptr);
    const std::string window = std::to_string(reinterpret_cast<std::uintptr_t>(core));
    HANDLE helper = MSWindowsClipboardHelperTests::start_program(
        "\"" + MSWindowsLocalPeer::program_directory() + "\\input-leap-clipboard.exe\" " +
        std::to_string(GetCurrentProcessId()) + " " + window + " " + window);
    ASSERT_NE(helper, nullptr);

    // the helper sends messages to the window
    auto wait_until = [](const std::function<bool()>& condition, std::chrono::milliseconds time) {
        const auto limit = std::chrono::steady_clock::now() + time;
        bool result = condition();
        while (!result && std::chrono::steady_clock::now() < limit) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                DispatchMessageW(&msg);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            result = condition();
        }
        return result;
    };
    auto has_ended = [helper]() { return WaitForSingleObject(helper, 0) == WAIT_OBJECT_0; };
    EXPECT_TRUE(wait_until(&MSWindowsClipboardHelperTests::helper_has_window,
                           std::chrono::seconds(15)));
    EXPECT_FALSE(wait_until(has_ended, std::chrono::milliseconds(2500)));

    DestroyWindow(core);
    EXPECT_TRUE(wait_until(has_ended, std::chrono::seconds(5)));
    TerminateProcess(helper, 0);
    CloseHandle(helper);
}

TEST_F(MSWindowsClipboardHelperTests, files_disappear_with_the_program)
{
    offer_files(list_of_files({5ull * 1024 * 1024 * 1024}));
    worker_.reset();
    for (int i = 0; i < 500 && IsClipboardFormatAvailable(descriptors_format()); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_FALSE(IsClipboardFormatAvailable(descriptors_format()));
    EXPECT_FALSE(helper_has_window());
    worker_ = std::make_unique<MSWindowsClipboardWorker>(&events_);
}

// A helper in this process that answers as the test wants it to.
class MSWindowsClipboardFakeHelperTests : public MSWindowsClipboardWorkerTests {
public:
    MSWindowsClipboardFakeHelperTests()
    {
        worker_.reset();
        worker_ = std::make_unique<MSWindowsClipboardWorker>(
            &events_, [this](const std::string& command_line) -> void* {
                // "<program>" <process> <window of the worker> <window of the file link>
                std::stringstream arguments(command_line.substr(command_line.rfind('"') + 1));
                unsigned long long pid = 0;
                unsigned long long window = 0;
                arguments >> pid >> window;
                worker_window_ = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(window));
                // the worker ends a helper that does not end by itself, which must not work here
                return OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                   GetCurrentProcessId());
            });
        for (int i = 0; i < 500 && worker_window_ == nullptr; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_NE(worker_window_.load(), nullptr);

        auto created = std::make_shared<std::promise<HWND>>();
        auto window = created->get_future();
        thread_ = std::thread([this, created]() {
            HWND hwnd = CreateWindowExW(0, L"Static", L"fake helper", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                        nullptr, GetModuleHandleW(nullptr), nullptr);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&procedure));
            created->set_value(hwnd);
            MSG msg;
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                DispatchMessageW(&msg);
            }
            DestroyWindow(hwnd);
        });
        window_ = window.get();
        worker_->offers_available();
    }

    ~MSWindowsClipboardFakeHelperTests() override
    {
        worker_.reset();
        PostMessageW(window_, WM_APP, 0, 0);
        thread_.join();
        worker_ = std::make_unique<MSWindowsClipboardWorker>(&events_);
    }

    static LRESULT CALLBACK procedure(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
    {
        auto* self = reinterpret_cast<MSWindowsClipboardFakeHelperTests*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_APP) {
            PostQuitMessage(0);
            return 0;
        }
        if (msg == WM_CLOSE) {
            // the worker does not need it anymore. the thread ends with the test.
            return 0;
        }
        if (msg == WM_COPYDATA) {
            const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(lparam);
            if (data->dwData == kClipboardHelperOfferMagic) {
                std::lock_guard<std::mutex> lock(self->mutex_);
                std::uint32_t sequence = 0;
                std::uint64_t hash = 0;
                std::string contents;
                if (decode_clipboard_helper_offer(data->lpData, data->cbData, sequence, hash,
                                                  contents)) {
                    self->sequences_.push_back(sequence);
                    self->changed_.notify_all();
                }
            }
            return TRUE;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    void tell_worker(std::uint32_t magic, const std::string& payload)
    {
        COPYDATASTRUCT data;
        data.dwData = magic;
        data.cbData = static_cast<DWORD>(payload.size());
        data.lpData = const_cast<char*>(payload.data());
        DWORD_PTR result = 0;
        EXPECT_NE(SendMessageTimeoutW(worker_window_, WM_COPYDATA, 0,
                                      reinterpret_cast<LPARAM>(&data), SMTO_NORMAL, 5000, &result),
                  0);
    }

    void say_hello()
    {
        const auto window = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(window_));
        tell_worker(kClipboardHelperHelloMagic,
                    encode_clipboard_helper_hello(window, GetCurrentProcessId(), window));
    }

    bool wait_for_offers(std::size_t count, int milliseconds = 5000)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, std::chrono::milliseconds(milliseconds),
                                 [&]() { return sequences_.size() >= count; });
    }

    // the old way, in which the worker itself puts the files on the clipboard
    static bool offered_without_helper(int milliseconds)
    {
        for (int i = 0; i < milliseconds / 10; ++i) {
            if (IsClipboardFormatAvailable(CF_HDROP)) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    ClipboardOffer offer_files(const MarshalledClipboardPtr& list)
    {
        auto offer = MSWindowsClipboardHelperTests::describe(list);
        worker_->offer(offer);
        EXPECT_TRUE(worker_->deliver(list));
        return offer;
    }

    std::atomic<HWND> worker_window_{nullptr};
    HWND window_ = nullptr;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<std::uint32_t> sequences_;
};

TEST_F(MSWindowsClipboardFakeHelperTests, an_outdated_offer_is_made_again)
{
    say_hello();
    auto offer = offer_files(MSWindowsClipboardHelperTests::list_of_files({100}));
    ASSERT_TRUE(wait_for_offers(1));
    tell_worker(kClipboardHelperOfferResultMagic,
                encode_clipboard_helper_offer_result(offer.hash,
                                                     ClipboardHelperOfferResult::Outdated));
    EXPECT_TRUE(wait_for_offers(2));
    EXPECT_FALSE(IsClipboardFormatAvailable(CF_HDROP));

    // unless the user has copied something here
    worker_->discard_updates();
    tell_worker(kClipboardHelperOfferResultMagic,
                encode_clipboard_helper_offer_result(offer.hash,
                                                     ClipboardHelperOfferResult::Outdated));
    EXPECT_FALSE(wait_for_offers(3, 1000));
    EXPECT_FALSE(IsClipboardFormatAvailable(CF_HDROP));
}

TEST_F(MSWindowsClipboardFakeHelperTests, files_are_offered_without_a_helper_that_cannot)
{
    say_hello();
    auto offer = offer_files(MSWindowsClipboardHelperTests::list_of_files({100}));
    ASSERT_TRUE(wait_for_offers(1));
    EXPECT_FALSE(offered_without_helper(500));
    tell_worker(kClipboardHelperOfferResultMagic,
                encode_clipboard_helper_offer_result(offer.hash,
                                                     ClipboardHelperOfferResult::Failed));
    EXPECT_TRUE(offered_without_helper(2000));
}

TEST_F(MSWindowsClipboardFakeHelperTests, files_are_offered_without_a_helper_that_does_not_answer)
{
    say_hello();
    offer_files(MSWindowsClipboardHelperTests::list_of_files({100}));
    ASSERT_TRUE(wait_for_offers(1));
    EXPECT_TRUE(offered_without_helper(6000));
}

TEST_F(MSWindowsClipboardFakeHelperTests, files_wait_for_a_helper_that_has_just_been_started)
{
    offer_files(MSWindowsClipboardHelperTests::list_of_files({100}));
    EXPECT_FALSE(offered_without_helper(500));
    say_hello();
    EXPECT_TRUE(wait_for_offers(1, 1000));
}

TEST_F(MSWindowsClipboardFakeHelperTests, files_are_handed_over_to_a_helper_that_starts_late)
{
    offer_files(MSWindowsClipboardHelperTests::list_of_files({100}));
    EXPECT_TRUE(offered_without_helper(6000));
    say_hello();
    EXPECT_TRUE(wait_for_offers(1, 1000));
}

} // namespace inputleap
