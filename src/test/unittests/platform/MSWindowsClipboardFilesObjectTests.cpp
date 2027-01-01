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

#include "platform/MSWindowsClipboardFilesObject.h"

#include "common/DataDirectories.h"
#include "inputleap/Clipboard.h"
#include "inputleap/ClipboardData.h"
#include "inputleap/ClipboardFiles.h"
#include "io/filesystem.h"

#include <gtest/gtest.h>

#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace inputleap {

namespace {

struct OfferedFile {
    std::string path;
    std::string contents;
    bool is_directory = false;
};

// 2024-02-29 12:34:56 UTC, in 100 ns since 1601
const std::uint64_t kOfferedFileTime = 133536836960000000ull;

// The screen that has the files. It answers on a thread of its own, like the network does.
class OfferingScreen {
public:
    explicit OfferingScreen(std::vector<OfferedFile> files) :
        files_{std::move(files)}
    {
        thread_ = std::thread([this]() { answer_requests(); });
    }

    ~OfferingScreen()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            changed_.notify_all();
        }
        thread_.join();
    }

    void connect(const std::shared_ptr<ClipboardFileReader>& reader)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        reader_ = reader;
    }

    void request(const ClipboardFileRequestInfo& request)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++requests_;
        waiting_.push_back(request);
        changed_.notify_all();
    }

    std::size_t requests() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return requests_;
    }

    bool wait_for_requests(std::size_t count)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(10),
                                 [&]() { return requests_ >= count; });
    }

    /// While it is silent, it only collects the requests.
    void set_silent(bool silent)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        silent_ = silent;
        changed_.notify_all();
    }

    /// The file is not there anymore.
    void remove_file(std::size_t index)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        removed_.insert(index);
    }

    /// Makes the connection slow: a pause after every piece of 32 KB.
    void set_pause(std::chrono::milliseconds pause)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pause_ = pause;
    }

private:
    void answer_requests()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
            changed_.wait(lock, [this]() { return stop_ || (!silent_ && !waiting_.empty()); });
            if (stop_) {
                return;
            }
            const ClipboardFileRequestInfo request = waiting_.front();
            waiting_.pop_front();
            auto reader = reader_.lock();
            const bool removed = removed_.count(request.index) != 0;
            const auto pause = pause_;
            if (!reader) {
                continue;
            }

            lock.unlock();
            ClipboardFileChunkInfo chunk;
            chunk.hash = request.hash;
            chunk.index = request.index;
            chunk.part = true;
            if (removed) {
                chunk.offset = request.offset;
                chunk.unavailable = true;
                reader->add(chunk);
            }
            else {
                const std::string& contents = files_[request.index].contents;
                const std::size_t end = static_cast<std::size_t>(request.offset) + request.length;
                for (auto at = static_cast<std::size_t>(request.offset); at < end;) {
                    const std::size_t size = (std::min)(end - at, std::size_t{32 * 1024});
                    chunk.offset = at;
                    chunk.data = contents.substr(at, size);
                    at += size;
                    chunk.complete = at == end;
                    reader->add(chunk);
                    if (pause.count() != 0) {
                        std::this_thread::sleep_for(pause);
                    }
                }
            }
            lock.lock();
        }
    }

    const std::vector<OfferedFile> files_;
    std::thread thread_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::weak_ptr<ClipboardFileReader> reader_;
    std::deque<ClipboardFileRequestInfo> waiting_;
    std::set<std::size_t> removed_;
    std::size_t requests_ = 0;
    std::chrono::milliseconds pause_{0};
    bool silent_ = false;
    bool stop_ = false;
};

std::string some_contents(std::size_t size, unsigned int seed)
{
    std::string contents(size, '\0');
    for (std::size_t i = 0; i < size; ++i) {
        contents[i] = static_cast<char>((i * 31 + (i >> 8) * 7 + seed) & 0xff);
    }
    return contents;
}

std::string read_whole_file(const fs::path& path)
{
    std::ifstream stream;
    open_utf8_path(stream, path, std::ios::in | std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

UINT descriptors_format()
{
    return RegisterClipboardFormatW(L"FileGroupDescriptorW");
}

UINT contents_format()
{
    return RegisterClipboardFormatW(L"FileContents");
}

FORMATETC format_etc(UINT format, DWORD medium, LONG index = -1)
{
    FORMATETC result = {};
    result.cfFormat = static_cast<CLIPFORMAT>(format);
    result.dwAspect = DVASPECT_CONTENT;
    result.lindex = index;
    result.tymed = medium;
    return result;
}

// Returns false once the thread is to end.
bool pump_messages()
{
    bool go_on = true;
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        go_on = go_on && msg.message != WM_QUIT;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return go_on;
}

// Invokes the "Paste" command that the shell has for a folder, like Explorer does.
HRESULT invoke_paste(const fs::path& folder)
{
    PIDLIST_ABSOLUTE item = nullptr;
    HRESULT result = SHParseDisplayName(folder.c_str(), nullptr, &item, 0, nullptr);
    if (FAILED(result)) {
        return result;
    }
    IShellFolder* parent = nullptr;
    PCUITEMID_CHILD child = nullptr;
    IContextMenu* menu = nullptr;
    result = SHBindToParent(item, __uuidof(IShellFolder), reinterpret_cast<void**>(&parent),
                            &child);
    if (SUCCEEDED(result)) {
        result = parent->GetUIObjectOf(nullptr, 1, &child, __uuidof(IContextMenu), nullptr,
                                       reinterpret_cast<void**>(&menu));
        parent->Release();
    }
    if (SUCCEEDED(result)) {
        HMENU popup = CreatePopupMenu();
        result = menu->QueryContextMenu(popup, 0, 1, 0x7fff, CMF_NORMAL);
        if (SUCCEEDED(result)) {
            CMINVOKECOMMANDINFO command = {};
            command.cbSize = sizeof(command);
            command.lpVerb = "paste";
            command.nShow = SW_SHOWNORMAL;
            result = menu->InvokeCommand(&command);
        }
        DestroyMenu(popup);
        menu->Release();
    }
    CoTaskMemFree(item);
    return result;
}

// where the program that pastes gets its folder from
const wchar_t kPasteFolderVariable[] = L"INPUTLEAP_TEST_PASTE_FOLDER";

/* A program that pastes into a folder, like Explorer. Windows does not paste if the program that
   offers the files does it: it starts, but does not fetch anything. */
class PastingProgram {
public:
    explicit PastingProgram(const fs::path& folder)
    {
        // this program again, with MSWindowsPastingProgram from below
        std::vector<wchar_t> path(32768);
        GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        std::wstring command = L"\"" + std::wstring(path.data()) +
                               L"\" --gtest_also_run_disabled_tests"
                               L" --gtest_filter=MSWindowsPastingProgram.*";
        SetEnvironmentVariableW(kPasteFolderVariable, folder.c_str());
        STARTUPINFOW startup = {};
        startup.cb = sizeof(startup);
        if (!CreateProcessW(nullptr, &command[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &startup, &process_)) {
            ADD_FAILURE() << "cannot start the program that pastes, error " << GetLastError();
        }
        SetEnvironmentVariableW(kPasteFolderVariable, nullptr);
    }

    ~PastingProgram()
    {
        if (process_.hProcess == nullptr) {
            return;
        }
        PostThreadMessageW(process_.dwThreadId, WM_QUIT, 0, 0);
        if (WaitForSingleObject(process_.hProcess, 5000) != WAIT_OBJECT_0) {
            TerminateProcess(process_.hProcess, 1);
        }
        CloseHandle(process_.hThread);
        CloseHandle(process_.hProcess);
    }

    bool is_running() const
    {
        return process_.hProcess != nullptr &&
               WaitForSingleObject(process_.hProcess, 0) == WAIT_TIMEOUT;
    }

    /// Adds the titles and texts of the windows that it shows.
    void collect_texts(std::set<std::string>& texts) const
    {
        Collector collector = {process_.dwProcessId, &texts};
        EnumWindows(&add_text, reinterpret_cast<LPARAM>(&collector));
    }

private:
    struct Collector {
        DWORD pid;
        std::set<std::string>* texts;
    };

    static BOOL CALLBACK add_text(HWND window, LPARAM param)
    {
        const auto& collector = *reinterpret_cast<const Collector*>(param);
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        if (pid == collector.pid && IsWindowVisible(window)) {
            wchar_t text[300] = {};
            DWORD_PTR length = 0;
            SendMessageTimeoutW(window, WM_GETTEXT, 300, reinterpret_cast<LPARAM>(text),
                                SMTO_ABORTIFHUNG, 200, &length);
            if (text[0] != L'\0') {
                collector.texts->insert(fs::path(text).u8string());
            }
            if (GetAncestor(window, GA_ROOT) == window) {
                EnumChildWindows(window, &add_text, param);
            }
        }
        return TRUE;
    }

    PROCESS_INFORMATION process_ = {};
};

} // namespace

class MSWindowsClipboardFilesObjectTests : public ::testing::Test {
public:
    MSWindowsClipboardFilesObjectTests()
    {
        // for the free-threaded marshaler
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::error_code ec;
        folder_ = fs::temp_directory_path() /
                  ("input-leap-paste-" + std::to_string(GetCurrentProcessId()));
        fs::remove_all(folder_, ec);
        fs::create_directories(folder_);
    }

    ~MSWindowsClipboardFilesObjectTests() override
    {
        if (object_ != nullptr) {
            object_->reader()->set_connected(false);
            object_->Release();
        }
        std::error_code ec;
        fs::remove_all(folder_, ec);
        CoUninitialize();
    }

    static std::string marshalled(const std::vector<OfferedFile>& files)
    {
        ClipboardFileList::Builder builder;
        std::string times;
        for (const auto& file : files) {
            const std::uint64_t time = file.is_directory ? 0 : kOfferedFileTime;
            if (file.is_directory) {
                EXPECT_TRUE(builder.add_directory(file.path));
            }
            else {
                EXPECT_TRUE(builder.add_file_size(file.path, file.contents.size()));
            }
            for (int shift = 56; shift >= 0; shift -= 8) {
                times.push_back(static_cast<char>((time >> shift) & 0xff));
            }
        }
        Clipboard clipboard;
        clipboard.open(0);
        clipboard.clear();
        clipboard.add(IClipboard::kFiles, builder.finish_listing());
        clipboard.add(IClipboard::kFileTimes, times);
        clipboard.close();
        return marshall_clipboard(clipboard)->data();
    }

    void offer(const std::vector<OfferedFile>& files)
    {
        files_ = files;
        screen_ = std::make_unique<OfferingScreen>(files);
        object_ = MSWindowsClipboardFilesObject::create(
            1234, marshalled(files),
            [this](const ClipboardFileRequestInfo& request) { screen_->request(request); },
            [this](const ClipboardTransferProgress& progress) {
                std::lock_guard<std::mutex> lock(progress_mutex_);
                progress_.push_back(progress);
            });
        ASSERT_NE(object_, nullptr);
        screen_->connect(object_->reader());
    }

    // some files, one of them in a folder and larger than what is fetched at a time
    void offer_some_files()
    {
        offer({{"folder", "", true},
               {"folder/inner.bin", some_contents(3 * 1024 * 1024 + 123, 1), false},
               {"empty.txt", "", false},
               {"outer.txt", "hello", false}});
    }

    HRESULT get_data(UINT format, DWORD medium_type, STGMEDIUM& medium, LONG index = -1)
    {
        FORMATETC wanted = format_etc(format, medium_type, index);
        return object_->GetData(&wanted, &medium);
    }

    // reads the rest of a stream in blocks of the size that Explorer uses
    template<class Stream>
    static HRESULT read_all(Stream* stream, std::string& data)
    {
        std::vector<char> buffer(256 * 1024);
        while (true) {
            ULONG count = 0;
            HRESULT result = stream->Read(buffer.data(), static_cast<ULONG>(buffer.size()), &count);
            if (FAILED(result) || count == 0) {
                return result;
            }
            data.append(buffer.data(), count);
        }
    }

    static std::vector<fs::path> paths_of(HGLOBAL list)
    {
        std::vector<fs::path> paths;
        auto drop = static_cast<HDROP>(list);
        const UINT count = DragQueryFileW(drop, 0xffffffffu, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            std::vector<wchar_t> path(DragQueryFileW(drop, i, nullptr, 0) + 1);
            DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size()));
            paths.push_back(fs::path(path.data()));
        }
        return paths;
    }

    static std::uint64_t time_of(const fs::path& path)
    {
        std::error_code ec;
        auto time = fs::last_write_time(path, ec);
        return static_cast<std::uint64_t>(time.time_since_epoch().count());
    }

    // whether all offered files are in the folder with their contents
    bool arrived_in(const fs::path& folder) const
    {
        for (const auto& file : files_) {
            const fs::path path = folder / fs::u8path(file.path);
            std::error_code ec;
            if (file.is_directory) {
                if (!fs::is_directory(path, ec)) {
                    return false;
                }
            }
            else if (fs::file_size(path, ec) != file.contents.size() || ec ||
                     read_whole_file(path) != file.contents) {
                return false;
            }
        }
        return true;
    }

    /* Puts the files on the clipboard and pastes them into the folder with the shell's own command.
       Like Explorer, it does not get them as files on this computer. Returns false if they have not
       arrived after some time. */
    bool paste_like_explorer(int seconds, std::set<std::string>& texts)
    {
        object_->set_drop_list_filter([](unsigned long) { return true; });

        // InputLeap: a thread that takes care of the clipboard
        auto placed = std::make_shared<std::promise<HRESULT>>();
        auto end = std::make_shared<std::atomic<bool>>(false);
        auto placed_result = placed->get_future();
        MSWindowsClipboardFilesObject* object = object_;
        std::thread owner([placed, end, object]() {
            OleInitialize(nullptr);
            HRESULT result = CLIPBRD_E_CANT_OPEN;
            for (int i = 0; i < 200 && result == CLIPBRD_E_CANT_OPEN; ++i) {
                result = OleSetClipboard(object);
                if (result == CLIPBRD_E_CANT_OPEN) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
            placed->set_value(result);
            while (!*end) {
                pump_messages();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            OleSetClipboard(nullptr);
            OleUninitialize();
        });
        EXPECT_EQ(placed_result.get(), S_OK);

        // nothing may be fetched before somebody pastes
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        EXPECT_EQ(screen_->requests(), 0u);

        // Explorer
        bool arrived = false;
        {
            PastingProgram program(folder_);
            const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
            while (!arrived && program.is_running() && std::chrono::steady_clock::now() < limit) {
                program.collect_texts(texts);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                // the files are left alone while the shell writes them
                BOOL busy = FALSE;
                object_->InOperation(&busy);
                arrived = !busy && arrived_in(folder_);
            }
            EXPECT_TRUE(program.is_running()) << "the program that pastes has ended";
        }
        *end = true;
        owner.join();
        return arrived;
    }

    std::vector<OfferedFile> files_;
    std::unique_ptr<OfferingScreen> screen_;
    MSWindowsClipboardFilesObject* object_ = nullptr;
    fs::path folder_;
    std::mutex progress_mutex_;
    std::vector<ClipboardTransferProgress> progress_;
};

TEST_F(MSWindowsClipboardFilesObjectTests, lists_the_files_without_fetching_them)
{
    offer_some_files();

    STGMEDIUM medium = {};
    ASSERT_EQ(get_data(descriptors_format(), TYMED_HGLOBAL, medium), S_OK);
    const auto* group = static_cast<const FILEGROUPDESCRIPTORW*>(GlobalLock(medium.hGlobal));
    ASSERT_NE(group, nullptr);
    ASSERT_EQ(group->cItems, 4u);
    EXPECT_EQ(std::wstring(group->fgd[0].cFileName), L"folder");
    EXPECT_NE(group->fgd[0].dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY, 0u);
    EXPECT_EQ(std::wstring(group->fgd[1].cFileName), L"folder\\inner.bin");
    EXPECT_EQ(group->fgd[1].dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY, 0u);
    EXPECT_EQ(group->fgd[1].nFileSizeLow, 3u * 1024 * 1024 + 123);
    EXPECT_EQ(group->fgd[1].nFileSizeHigh, 0u);
    EXPECT_NE(group->fgd[1].dwFlags & FD_FILESIZE, 0u);
    // lets Explorer show how far it is
    EXPECT_NE(group->fgd[1].dwFlags & FD_PROGRESSUI, 0u);
    EXPECT_NE(group->fgd[1].dwFlags & FD_WRITESTIME, 0u);
    EXPECT_EQ((static_cast<std::uint64_t>(group->fgd[1].ftLastWriteTime.dwHighDateTime) << 32) |
                  group->fgd[1].ftLastWriteTime.dwLowDateTime,
              kOfferedFileTime);
    EXPECT_EQ(std::wstring(group->fgd[3].cFileName), L"outer.txt");
    GlobalUnlock(medium.hGlobal);
    ReleaseStgMedium(&medium);

    ASSERT_EQ(get_data(RegisterClipboardFormatW(L"Preferred DropEffect"), TYMED_HGLOBAL, medium),
              S_OK);
    const auto* effect = static_cast<const DWORD*>(GlobalLock(medium.hGlobal));
    ASSERT_NE(effect, nullptr);
    EXPECT_EQ(*effect, static_cast<DWORD>(DROPEFFECT_COPY));
    GlobalUnlock(medium.hGlobal);
    ReleaseStgMedium(&medium);

    // marks them as those of InputLeap, or they would be sent back
    ASSERT_EQ(get_data(RegisterClipboardFormatW(L"InputLeapOwnership"), TYMED_HGLOBAL, medium),
              S_OK);
    ReleaseStgMedium(&medium);

    EXPECT_EQ(screen_->requests(), 0u);
}

TEST_F(MSWindowsClipboardFilesObjectTests, mentions_files_on_this_computer_last)
{
    // Explorer takes the first format that it knows, and nothing at all if it is this one and it
    // does not get it
    offer_some_files();
    IEnumFORMATETC* formats = nullptr;
    ASSERT_EQ(object_->EnumFormatEtc(DATADIR_GET, &formats), S_OK);
    std::vector<UINT> order;
    FORMATETC format = {};
    while (formats->Next(1, &format, nullptr) == S_OK) {
        order.push_back(format.cfFormat);
        EXPECT_EQ(object_->QueryGetData(&format), S_OK);
    }
    formats->Release();
    ASSERT_GE(order.size(), 3u);
    EXPECT_EQ(order[0], descriptors_format());
    EXPECT_EQ(order[1], contents_format());
    EXPECT_EQ(std::count(order.begin(), order.end(), static_cast<UINT>(CF_HDROP)), 1);
    EXPECT_EQ(order.back(), static_cast<UINT>(CF_HDROP));

    FORMATETC text = format_etc(CF_UNICODETEXT, TYMED_HGLOBAL);
    EXPECT_TRUE(FAILED(object_->QueryGetData(&text)));
}

TEST_F(MSWindowsClipboardFilesObjectTests, fetches_a_file_while_it_is_read)
{
    offer_some_files();
    STGMEDIUM medium = {};
    ASSERT_EQ(get_data(contents_format(), TYMED_ISTREAM, medium, 1), S_OK);
    ASSERT_EQ(medium.tymed, static_cast<DWORD>(TYMED_ISTREAM));

    STATSTG stat = {};
    ASSERT_EQ(medium.pstm->Stat(&stat, STATFLAG_DEFAULT), S_OK);
    EXPECT_EQ(stat.cbSize.QuadPart, files_[1].contents.size());
    ASSERT_NE(stat.pwcsName, nullptr);
    EXPECT_EQ(std::wstring(stat.pwcsName), L"inner.bin");
    CoTaskMemFree(stat.pwcsName);
    EXPECT_EQ(screen_->requests(), 0u);

    std::string data;
    EXPECT_EQ(read_all(medium.pstm, data), S_OK);
    EXPECT_TRUE(data == files_[1].contents);

    // from somewhere in the middle, and with a copy of the stream
    LARGE_INTEGER position;
    position.QuadPart = -10;
    ULARGE_INTEGER reached = {};
    ASSERT_EQ(medium.pstm->Seek(position, STREAM_SEEK_END, &reached), S_OK);
    EXPECT_EQ(reached.QuadPart, files_[1].contents.size() - 10);
    decltype(medium.pstm) copy = nullptr;
    ASSERT_EQ(medium.pstm->Clone(&copy), S_OK);
    data.clear();
    EXPECT_EQ(read_all(copy, data), S_OK);
    EXPECT_EQ(data, files_[1].contents.substr(files_[1].contents.size() - 10));
    copy->Release();
    ReleaseStgMedium(&medium);

    // an empty file has nothing to fetch
    ASSERT_EQ(get_data(contents_format(), TYMED_ISTREAM, medium, 2), S_OK);
    data.clear();
    EXPECT_EQ(read_all(medium.pstm, data), S_OK);
    EXPECT_TRUE(data.empty());
    ReleaseStgMedium(&medium);

    // a folder has no contents, and there is more than one file
    EXPECT_TRUE(FAILED(get_data(contents_format(), TYMED_ISTREAM, medium, 0)));
    EXPECT_TRUE(FAILED(get_data(contents_format(), TYMED_ISTREAM, medium, 4)));
    EXPECT_TRUE(FAILED(get_data(contents_format(), TYMED_ISTREAM, medium, -1)));
}

TEST_F(MSWindowsClipboardFilesObjectTests, reading_fails_if_the_file_is_gone)
{
    offer_some_files();
    screen_->remove_file(3);
    STGMEDIUM medium = {};
    ASSERT_EQ(get_data(contents_format(), TYMED_ISTREAM, medium, 3), S_OK);
    char buffer[16];
    ULONG count = 7;
    EXPECT_EQ(medium.pstm->Read(buffer, sizeof(buffer), &count),
              HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));
    EXPECT_EQ(count, 0u);
    ReleaseStgMedium(&medium);
}

TEST_F(MSWindowsClipboardFilesObjectTests, reading_ends_when_the_connection_is_lost)
{
    offer({{"large.bin", some_contents(20 * 1024 * 1024, 3), false}});
    STGMEDIUM medium = {};
    ASSERT_EQ(get_data(contents_format(), TYMED_ISTREAM, medium), S_OK);
    std::vector<char> buffer(1024 * 1024);
    ULONG count = 0;
    ASSERT_EQ(medium.pstm->Read(buffer.data(), 1000, &count), S_OK);
    ASSERT_EQ(count, 1000u);

    // a part of what is wanted may be there, but that must not look like the end of the file
    screen_->set_silent(true);
    auto stream = medium.pstm;
    auto reading = std::async(std::launch::async, [stream]() {
        std::string rest;
        return read_all(stream, rest);
    });
    EXPECT_EQ(reading.wait_for(std::chrono::seconds(1)), std::future_status::timeout);
    object_->reader()->set_connected(false);
    ASSERT_EQ(reading.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(reading.get(), HRESULT_FROM_WIN32(ERROR_NETNAME_DELETED));
    ReleaseStgMedium(&medium);
}

TEST_F(MSWindowsClipboardFilesObjectTests, other_programs_get_files_on_this_computer)
{
    offer_some_files();
    STGMEDIUM medium = {};
    ASSERT_EQ(get_data(CF_HDROP, TYMED_HGLOBAL, medium), S_OK);
    auto paths = paths_of(medium.hGlobal);
    ReleaseStgMedium(&medium);

    // the folder counts as one
    ASSERT_EQ(paths.size(), 3u);
    const fs::path directory = paths[0].parent_path();
    EXPECT_TRUE(arrived_in(directory));
    EXPECT_EQ(time_of(directory / "outer.txt"), kOfferedFileTime);
    EXPECT_EQ(time_of(directory / "folder" / "inner.bin"), kOfferedFileTime);
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        ASSERT_FALSE(progress_.empty());
        EXPECT_EQ(progress_.back().state, ClipboardTransferProgress::State::Completed);
        EXPECT_EQ(progress_.back().received, files_[1].contents.size() + 5);
    }

    // they are here now
    const std::size_t requests = screen_->requests();
    ASSERT_EQ(get_data(CF_HDROP, TYMED_HGLOBAL, medium), S_OK);
    EXPECT_TRUE(paths_of(medium.hGlobal) == paths);
    ReleaseStgMedium(&medium);
    EXPECT_EQ(screen_->requests(), requests);
}

TEST_F(MSWindowsClipboardFilesObjectTests, explorer_does_not_get_files_on_this_computer)
{
    // it asks for them whenever the clipboard changes, without anybody pasting
    offer_some_files();
    bool asked = false;
    object_->set_drop_list_filter([&asked](unsigned long) {
        asked = true;
        return true;
    });
    STGMEDIUM medium = {};
    EXPECT_EQ(get_data(CF_HDROP, TYMED_HGLOBAL, medium), DV_E_FORMATETC);
    EXPECT_TRUE(asked);
    EXPECT_EQ(screen_->requests(), 0u);

    EXPECT_TRUE(MSWindowsClipboardFilesObject::looks_at_files_without_paste("explorer.exe"));
    EXPECT_TRUE(MSWindowsClipboardFilesObject::looks_at_files_without_paste("Explorer.EXE"));
    EXPECT_TRUE(MSWindowsClipboardFilesObject::looks_at_files_without_paste("svchost.exe"));
    EXPECT_FALSE(MSWindowsClipboardFilesObject::looks_at_files_without_paste("notepad.exe"));
    EXPECT_FALSE(MSWindowsClipboardFilesObject::looks_at_files_without_paste("an unknown program"));
}

TEST_F(MSWindowsClipboardFilesObjectTests, waiting_ends_when_something_else_is_offered)
{
    // an application that uses the clipboard without OLE keeps it open while it waits
    offer_some_files();
    screen_->set_silent(true);
    auto waiting = std::async(std::launch::async, [this]() {
        STGMEDIUM medium = {};
        return get_data(CF_HDROP, TYMED_HGLOBAL, medium);
    });
    ASSERT_TRUE(screen_->wait_for_requests(1));
    EXPECT_EQ(waiting.wait_for(std::chrono::milliseconds(500)), std::future_status::timeout);
    object_->give_up_waiting();
    ASSERT_EQ(waiting.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(waiting.get(), DV_E_FORMATETC);

    // the files go on arriving, for the next time
    screen_->set_silent(false);
    STGMEDIUM medium = {};
    ASSERT_EQ(get_data(CF_HDROP, TYMED_HGLOBAL, medium), S_OK);
    EXPECT_TRUE(arrived_in(paths_of(medium.hGlobal)[0].parent_path()));
    ReleaseStgMedium(&medium);
}

TEST_F(MSWindowsClipboardFilesObjectTests, is_only_made_for_files_that_can_be_offered)
{
    auto create = [](const std::string& contents) {
        auto* object = MSWindowsClipboardFilesObject::create(
            1, contents, [](const ClipboardFileRequestInfo&) {}, nullptr);
        if (object != nullptr) {
            object->Release();
            return true;
        }
        return false;
    };
    EXPECT_TRUE(create(marshalled({{"a.txt", "a", false}})));
    EXPECT_FALSE(create(marshalled({})));
    EXPECT_FALSE(create(""));

    // Windows has room for 259 characters
    EXPECT_TRUE(create(marshalled({{std::string(255, 'a') + "/bcd", "a", false}})));
    EXPECT_FALSE(create(marshalled({{std::string(255, 'a') + "/bcde", "a", false}})));

    // the contents came along, as from an older version
    ClipboardFileList::Builder builder;
    ASSERT_TRUE(builder.add_file("a.txt", "a"));
    Clipboard clipboard;
    clipboard.open(0);
    clipboard.clear();
    clipboard.add(IClipboard::kFiles, builder.finish());
    clipboard.close();
    EXPECT_FALSE(create(marshall_clipboard(clipboard)->data()));
}

// not a test, but what the PastingProgram does
TEST(MSWindowsPastingProgram, DISABLED_pastes_into_a_folder)
{
    std::vector<wchar_t> folder(32768);
    ASSERT_NE(GetEnvironmentVariableW(kPasteFolderVariable, folder.data(),
                                      static_cast<DWORD>(folder.size())), 0u);
    ASSERT_TRUE(SUCCEEDED(OleInitialize(nullptr)));
    ASSERT_EQ(invoke_paste(fs::path(folder.data())), S_OK);
    // the shell goes on in the background
    const auto limit = std::chrono::steady_clock::now() + std::chrono::minutes(1);
    while (pump_messages() && std::chrono::steady_clock::now() < limit) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    OleUninitialize();
}

TEST_F(MSWindowsClipboardFilesObjectTests, explorer_pastes_the_files)
{
    offer_some_files();
    std::set<std::string> texts;
    EXPECT_TRUE(paste_like_explorer(20, texts));
    EXPECT_EQ(time_of(folder_ / "outer.txt"), kOfferedFileTime);
    EXPECT_EQ(time_of(folder_ / "folder" / "inner.bin"), kOfferedFileTime);
}

TEST_F(MSWindowsClipboardFilesObjectTests, explorer_shows_how_far_a_large_file_is)
{
    // about 5 seconds: 160 pieces with a pause after each
    offer({{"large.bin", some_contents(5 * 1024 * 1024, 5), false}});
    screen_->set_pause(std::chrono::milliseconds(30));
    std::set<std::string> texts;
    EXPECT_TRUE(paste_like_explorer(40, texts));

    // whether there is a window depends on where the test runs, so this is only reported
    std::string shown;
    for (const auto& text : texts) {
        shown += (shown.empty() ? "" : " | ") + text;
    }
    std::cout << "[ NOTE     ] windows during a slow paste: "
              << (shown.empty() ? "none" : shown) << std::endl;
}

} // namespace inputleap
