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

/*
 * The clipboard helper, see ClipboardHelperMessages.h.
 *
 * usage: input-leap-clipboard <core process id> <core window> <core file window>
 *
 * A server or client that the service started runs with high privileges, and Windows withholds
 * clipboard contents that applications hand over on request from such a process. The core
 * therefore starts this program as the user at the console. It watches the clipboard, captures
 * the contents with the same converters as the core, and sends them to the core's clipboard
 * window.
 *
 * It also puts the files of other screens on the clipboard, see MSWindowsClipboardFilesObject. When
 * they are pasted, the application gets their contents from this program, which gets them from the
 * core. Files that are small together are fetched as soon as they are on the clipboard, so that
 * they can be pasted without a delay.
 *
 * It ends when the core does.
 */

#include "inputleap/Clipboard.h"
#include "inputleap/ClipboardData.h"
#include "inputleap/ClipboardFileReader.h"
#include "inputleap/ClipboardFiles.h"
#include "inputleap/ClipboardHelperMessages.h"
#include "platform/MSWindowsClipboard.h"
#include "platform/MSWindowsClipboardFileConverter.h"
#include "platform/MSWindowsClipboardFilesObject.h"
#include "platform/MSWindowsDebugOutputter.h"
#include "io/filesystem.h"
#include "arch/Arch.h"
#include "arch/win32/ArchMiscWindows.h"
#include "base/ILogOutputter.h"
#include "base/Log.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <ole2.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// the logging macros refer to inputleap::Log unqualified
using namespace inputleap;

namespace {

const wchar_t* const kHelperWindowClass = L"InputLeapClipboardHelper";
const wchar_t* const kHelperFileWindowClass = L"InputLeapClipboardHelperFiles";
const UINT_PTR kCaptureTimer = 1;
const UINT_PTR kPlaceTimer = 2;

// posted to the main window when the core has offered files
const UINT kMsgPlaceFiles = WM_APP + 1;

// like the core's worker: applications often change the clipboard several times in quick
// succession, so a capture starts only after the clipboard has been quiet for a short while
const UINT kCaptureDelayMs = 100;
const UINT kRetryDelayMs = 50;
const int kMaxRetries = 40;

// Other programs keep the clipboard open only briefly. The core waits a little longer than this.
const UINT kPlaceRetryDelayMs = 50;
const int kMaxPlaceRetries = 40;

// how long to wait for the core to take a request for a part of a file
const UINT kFileRequestTimeoutMs = 5000;

// how often to look whether the core is still there, and how long this program may take to end once
// it is not, as another program may keep it busy
const DWORD kCoreCheckIntervalMs = 1000;
const DWORD kEndLimitMs = 3000;

HWND g_window = nullptr;
HWND g_core = nullptr;
int g_retries = 0;
// whether the core asked for a capture that has not been answered yet
bool g_requested = false;
// the clipboard sequence number of the latest capture that the core has
DWORD g_sent_sequence = 0;

// where the core takes requests for the contents of files, and where it sends them
HWND g_core_files = nullptr;
HWND g_file_window = nullptr;

// files of another screen that are to be put on the clipboard
struct OfferedFiles {
    std::uint32_t sequence = 0;
    std::uint64_t hash = 0;
    std::string contents;
};

// state shared between the threads: the main one, the one that takes the contents of files, and
// those that Windows has for the calls of the applications that paste them
std::mutex g_files_mutex;
std::unique_ptr<OfferedFiles> g_offered;
bool g_connected = false;
std::vector<std::weak_ptr<ClipboardFileReader>> g_readers;
// what this program has put on the clipboard, if it is still needed
MSWindowsClipboardFilesObject* g_on_clipboard = nullptr;

// files that are being put on the clipboard. used only on the main thread.
struct Placement {
    MSWindowsClipboardFilesObject* object = nullptr;
    std::uint32_t sequence = 0;
    std::uint64_t hash = 0;
    int retries = 0;
};
Placement g_placement;

/* Passes the important messages of this program on to the core, whose log the user can see. They are
   sent from a thread of their own, because logging must not wait for another process. */
class CoreLogOutputter : public ILogOutputter {
public:
    explicit CoreLogOutputter(HWND core) : core_{core}
    {
        std::thread([this]() { send_lines(); }).detach();
    }

    /// Waits a moment until everything has been sent.
    void flush()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait_for(lock, std::chrono::seconds(1),
                          [this]() { return lines_.empty() && !sending_; });
    }

    void open(const char*) override { }
    void close() override { }
    void show(bool) override { }

    bool write(ELevel level, const char* message) override
    {
        if (level > kINFO) {
            return true;
        }
        // the core adds the time and the level again
        std::string text = message;
        const std::size_t time_end = text.find("] ");
        const std::size_t level_end = time_end == std::string::npos ? time_end
                                                                    : text.find(": ", time_end);
        if (level_end != std::string::npos) {
            text.erase(0, level_end + 2);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (lines_.size() < kMaxLines) {
            lines_.push_back(std::string(1, static_cast<char>(level)) + text);
            changed_.notify_all();
        }
        return true;
    }

private:
    void send_lines()
    {
        while (true) {
            std::string line;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                sending_ = false;
                changed_.notify_all();
                changed_.wait(lock, [this]() { return !lines_.empty(); });
                line = std::move(lines_.front());
                lines_.pop_front();
                sending_ = true;
            }
            COPYDATASTRUCT data;
            data.dwData = kClipboardHelperLogMagic;
            data.cbData = static_cast<DWORD>(line.size());
            data.lpData = &line[0];
            DWORD_PTR result = 0;
            SendMessageTimeoutW(core_, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data),
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 2000, &result);
        }
    }

    static const std::size_t kMaxLines = 1000;

    HWND core_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<std::string> lines_;
    bool sending_ = false;
};

bool send_to_core(ULONG_PTR magic, const std::string& payload)
{
    COPYDATASTRUCT data;
    data.dwData = magic;
    data.cbData = static_cast<DWORD>(payload.size());
    data.lpData = const_cast<char*>(payload.data());
    DWORD_PTR result = 0;
    if (!SendMessageTimeoutW(g_core, WM_COPYDATA, reinterpret_cast<WPARAM>(g_window),
                             reinterpret_cast<LPARAM>(&data), SMTO_ABORTIFHUNG | SMTO_BLOCK,
                             10000, &result)) {
        LOG_WARN("cannot send to the core (error %lu)", GetLastError());
        return false;
    }
    return result != 0;
}

void schedule_capture(UINT delay_ms)
{
    // restarts the timer if it is already running
    SetTimer(g_window, kCaptureTimer, delay_ms, nullptr);
}

void capture_and_send()
{
    // taken first, so that a change of the clipboard from here on is noticed
    const DWORD sequence = GetClipboardSequenceNumber();

    // contents put on the clipboard by InputLeap came from another screen
    if (MSWindowsClipboard::is_owned_by_us()) {
        if (g_requested) {
            // the core may not recognize them as InputLeap's; tell it, so that it does not
            // capture them by itself
            g_requested = false;
            if (!send_to_core(kClipboardHelperOwnedMagic, encode_clipboard_sequence(sequence))) {
                LOG_WARN("the core did not take the answer about the clipboard");
            }
        }
        return;
    }

    MSWindowsClipboard source(g_window);
    Clipboard clipboard;
    if (!Clipboard::copy(&clipboard, &source)) {
        // another application holds the clipboard open, usually only briefly
        if (++g_retries <= kMaxRetries) {
            schedule_capture(kRetryDelayMs);
        }
        else {
            LOG_WARN("cannot read the clipboard");
            g_retries = 0;
            g_requested = false;
        }
        return;
    }
    g_retries = 0;

    if (GetClipboardSequenceNumber() != sequence) {
        // the clipboard changed while it was being read
        schedule_capture(kCaptureDelayMs);
        return;
    }

    // where the files that the contents list are on this computer, so that the core can send
    // them when they are pasted on another screen
    std::vector<fs::path> paths;
    if (clipboard.open(0)) {
        if (clipboard.has(IClipboard::kFiles) &&
            MSWindowsClipboardFileConverter::take_listed_paths(clipboard.get(IClipboard::kFiles),
                                                               paths)) {
            clipboard.add(IClipboard::kFileTimes, marshall_clipboard_file_times(paths));
        }
        clipboard.close();
    }

    MarshalledClipboardPtr data = marshall_clipboard(clipboard);
    LOG_DEBUG("captured clipboard sequence %lu, size=%zu", static_cast<unsigned long>(sequence),
              data->size());

    if (!paths.empty()) {
        std::vector<std::string> utf8;
        for (const auto& path : paths) {
            utf8.push_back(path.u8string());
        }
        if (!send_to_core(kClipboardHelperPathsMagic, encode_clipboard_file_paths(sequence, utf8))) {
            LOG_WARN("the core did not take the paths of the files on the clipboard");
        }
    }
    g_requested = false;
    if (send_to_core(kClipboardHelperCaptureMagic,
                     encode_clipboard_capture(sequence, data->data()))) {
        g_sent_sequence = sequence;
    }
    else {
        LOG_WARN("the core did not take the clipboard contents");
    }
}

// Asks the core for a part of a file that is being pasted. Called on any thread.
void request_file_part(const ClipboardFileRequestInfo& request)
{
    std::string payload = encode_clipboard_file_request(request);
    COPYDATASTRUCT data;
    data.dwData = kClipboardHelperFileRequestMagic;
    data.cbData = static_cast<DWORD>(payload.size());
    data.lpData = &payload[0];
    DWORD_PTR result = 0;
    // the thread that takes the contents of files has to do so while it waits here, because the
    // core may be sending some
    if (!SendMessageTimeoutW(g_core_files, WM_COPYDATA, reinterpret_cast<WPARAM>(g_file_window),
                             reinterpret_cast<LPARAM>(&data), SMTO_NORMAL, kFileRequestTimeoutMs,
                             &result) ||
        result == 0) {
        LOG_WARN("the core did not take the request for a file (error %lu)", GetLastError());
    }
}

// Tells the core how far the files are that an application waits for. Called on any thread.
void report_progress(const ClipboardTransferProgress& progress)
{
    std::string payload = encode_clipboard_progress(progress);
    COPYDATASTRUCT data;
    data.dwData = kClipboardHelperProgressMagic;
    data.cbData = static_cast<DWORD>(payload.size());
    data.lpData = &payload[0];
    DWORD_PTR result = 0;
    SendMessageTimeoutW(g_core_files, WM_COPYDATA, reinterpret_cast<WPARAM>(g_file_window),
                        reinterpret_cast<LPARAM>(&data), SMTO_NORMAL, kFileRequestTimeoutMs,
                        &result);
}

void finish_placement(ClipboardHelperOfferResult result)
{
    KillTimer(g_window, kPlaceTimer);
    Placement placement = g_placement;
    g_placement = Placement{};

    if (result == ClipboardHelperOfferResult::Placed) {
        MSWindowsClipboardFilesObject* previous = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_files_mutex);
            previous = g_on_clipboard;
            g_on_clipboard = placement.object;
        }
        if (previous != nullptr) {
            previous->Release();
        }
    }
    else if (placement.object != nullptr) {
        placement.object->Release();
    }
    if (!send_to_core(kClipboardHelperOfferResultMagic,
                      encode_clipboard_helper_offer_result(placement.hash, result))) {
        LOG_WARN("the core did not take the answer about the files on the clipboard");
    }
    if (result == ClipboardHelperOfferResult::Placed && placement.object->reader()->fetch_all()) {
        LOG_INFO("fetching the files on the clipboard already, as they are small");
    }
}

void try_to_place_files()
{
    if (g_placement.object == nullptr) {
        return;
    }
    if (GetClipboardSequenceNumber() != g_placement.sequence) {
        // something else has been copied since the core looked, which may be newer
        LOG_INFO("the clipboard has changed, not putting files of another screen on it");
        finish_placement(ClipboardHelperOfferResult::Outdated);
        return;
    }
    HRESULT result = OleSetClipboard(g_placement.object);
    if (SUCCEEDED(result)) {
        LOG_INFO("put files of another screen on the clipboard");
        finish_placement(ClipboardHelperOfferResult::Placed);
    }
    else if (result == CLIPBRD_E_CANT_OPEN && ++g_placement.retries <= kMaxPlaceRetries) {
        SetTimer(g_window, kPlaceTimer, kPlaceRetryDelayMs, nullptr);
    }
    else {
        LOG_WARN("cannot put files of another screen on the clipboard (0x%08lx)",
                 static_cast<unsigned long>(result));
        finish_placement(ClipboardHelperOfferResult::Failed);
    }
}

// Puts the files that the core has offered on the clipboard.
void place_offered_files()
{
    std::unique_ptr<OfferedFiles> offered;
    {
        std::lock_guard<std::mutex> lock(g_files_mutex);
        offered = std::move(g_offered);
    }
    if (!offered) {
        return;
    }
    if (g_placement.object != nullptr) {
        // the core does not wait for the previous files anymore
        KillTimer(g_window, kPlaceTimer);
        g_placement.object->Release();
    }
    g_placement = Placement{};
    g_placement.sequence = offered->sequence;
    g_placement.hash = offered->hash;
    g_placement.object = MSWindowsClipboardFilesObject::create(
        offered->hash, offered->contents, &request_file_part, &report_progress);
    if (g_placement.object == nullptr) {
        finish_placement(ClipboardHelperOfferResult::Failed);
        return;
    }
    {
        // before the files are on the clipboard, as they may be read right away
        std::lock_guard<std::mutex> lock(g_files_mutex);
        g_placement.object->reader()->set_connected(g_connected);
        g_readers.erase(std::remove_if(g_readers.begin(), g_readers.end(),
                                       [](const std::weak_ptr<ClipboardFileReader>& reader) {
                                           return reader.expired();
                                       }),
                        g_readers.end());
        g_readers.push_back(g_placement.object->reader());
    }
    try_to_place_files();
}

// Frees what was on the clipboard once something else has replaced it. A paste that is still going
// on keeps what it needs.
void release_replaced_files()
{
    // only this thread changes the pointer
    MSWindowsClipboardFilesObject* object = g_on_clipboard;
    if (object == nullptr || OleIsCurrentClipboard(object) == S_OK) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_files_mutex);
        g_on_clipboard = nullptr;
    }
    object->Release();
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    switch (msg) {
    case WM_CLIPBOARDUPDATE:
        g_retries = 0;
        schedule_capture(kCaptureDelayMs);
        release_replaced_files();
        return 0;

    case kMsgPlaceFiles:
        place_offered_files();
        return 0;

    case WM_TIMER:
        if (wparam == kCaptureTimer) {
            KillTimer(hwnd, kCaptureTimer);
            capture_and_send();
        }
        else if (wparam == kPlaceTimer) {
            KillTimer(hwnd, kPlaceTimer);
            try_to_place_files();
        }
        return 0;

    case kClipboardHelperRequestMessage:
        // the core asks for a capture, maybe for one that was on its way already
        if (g_sent_sequence == 0 || g_sent_sequence != GetClipboardSequenceNumber()) {
            g_retries = 0;
            g_requested = true;
            schedule_capture(USER_TIMER_MINIMUM);
        }
        return 0;

    case WM_CLOSE:
        KillTimer(hwnd, kCaptureTimer);
        KillTimer(hwnd, kPlaceTimer);
        RemoveClipboardFormatListener(hwnd);
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool take_offered_files(const COPYDATASTRUCT* data)
{
    auto offered = std::make_unique<OfferedFiles>();
    if (!decode_clipboard_helper_offer(data->lpData, data->cbData, offered->sequence,
                                       offered->hash, offered->contents)) {
        LOG_WARN("ignoring a malformed offer of files");
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_files_mutex);
        g_offered = std::move(offered);
        if (g_on_clipboard != nullptr) {
            // the main thread may be waiting for files on behalf of an application that keeps the
            // clipboard open
            g_on_clipboard->give_up_waiting();
        }
    }
    return PostMessageW(g_window, kMsgPlaceFiles, 0, 0) != 0;
}

std::vector<std::shared_ptr<ClipboardFileReader>> current_readers()
{
    // note -- g_files_mutex must be locked on entry
    std::vector<std::shared_ptr<ClipboardFileReader>> readers;
    for (const auto& weak : g_readers) {
        auto reader = weak.lock();
        if (reader) {
            readers.push_back(std::move(reader));
        }
    }
    return readers;
}

bool take_file_chunk(const COPYDATASTRUCT* data)
{
    ClipboardFileChunkInfo chunk;
    if (!decode_clipboard_file_chunk(data->lpData, data->cbData, chunk)) {
        LOG_WARN("ignoring a malformed piece of a file");
        return false;
    }
    std::vector<std::shared_ptr<ClipboardFileReader>> readers;
    {
        std::lock_guard<std::mutex> lock(g_files_mutex);
        readers = current_readers();
    }
    // those that don't need it ignore it
    for (const auto& reader : readers) {
        reader->add(chunk);
    }
    return true;
}

void set_connected(bool connected)
{
    std::vector<std::shared_ptr<ClipboardFileReader>> readers;
    {
        std::lock_guard<std::mutex> lock(g_files_mutex);
        g_connected = connected;
        readers = current_readers();
    }
    for (const auto& reader : readers) {
        reader->set_connected(connected);
    }
}

bool take_connected(const COPYDATASTRUCT* data)
{
    if (data->lpData == nullptr || data->cbData != 1) {
        return false;
    }
    set_connected(*static_cast<const char*>(data->lpData) != 0);
    return true;
}

// Takes what the core sends about files, also while the main thread is busy.
LRESULT CALLBACK file_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    switch (msg) {
    case WM_COPYDATA: {
        const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(lparam);
        bool ok = false;
        if (data != nullptr && data->dwData == kClipboardHelperOfferMagic) {
            ok = take_offered_files(data);
        }
        else if (data != nullptr && data->dwData == kClipboardHelperFileChunkMagic) {
            ok = take_file_chunk(data);
        }
        else if (data != nullptr && data->dwData == kClipboardHelperConnectedMagic) {
            ok = take_connected(data);
        }
        return ok ? TRUE : FALSE;
    }

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

// Creates a message-only window, which is never shown and does not receive broadcast messages.
HWND create_message_window(HINSTANCE instance, const wchar_t* name, WNDPROC procedure)
{
    WNDCLASSEXW window_class = {};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = procedure;
    window_class.hInstance = instance;
    window_class.lpszClassName = name;
    if (RegisterClassExW(&window_class) == 0) {
        LOG_ERR("cannot register a window class (error %lu)", GetLastError());
        return nullptr;
    }
    HWND window = CreateWindowExW(0, name, L"InputLeap clipboard helper", 0, 0, 0, 0, 0,
                                  HWND_MESSAGE, nullptr, instance, nullptr);
    if (window == nullptr) {
        LOG_ERR("cannot create a window (error %lu)", GetLastError());
    }
    return window;
}

bool start_file_thread(HINSTANCE instance)
{
    auto window = std::make_shared<std::promise<HWND>>();
    auto created = window->get_future();
    std::thread([instance, window]() {
        window->set_value(create_message_window(instance, kHelperFileWindowClass, &file_wnd_proc));
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            DispatchMessageW(&msg);
        }
    }).detach();
    g_file_window = created.get();
    return g_file_window != nullptr;
}

// Ends this program if the core is gone without having ended it, e.g. because it was killed.
void watch_core(DWORD core_pid)
{
    // Windows does not let a program of the user wait for the end of one that the service has
    // started, but it tells whether a window is still there and whose it is
    DWORD owner = 0;
    while (GetWindowThreadProcessId(g_core, &owner) != 0 && owner == core_pid) {
        Sleep(kCoreCheckIntervalMs);
    }

    // what is being pasted does not arrive anymore
    set_connected(false);
    PostMessageW(g_window, WM_CLOSE, 0, 0);
    Sleep(kEndLimitMs);
    TerminateProcess(GetCurrentProcess(), 0);
}

} // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int)
{
    ArchMiscWindows::setInstanceWin32(instance);
    Arch arch;
    arch.init();
    // never destroyed, as other threads may still use it when this one ends
    Log& log = *new Log;
    log.insert(new MSWindowsDebugOutputter());
    log.setFilter("DEBUG");

    if (__argc != 4) {
        LOG_ERR("usage: input-leap-clipboard <core process id> <core window> <core file window>");
        return 1;
    }
    DWORD core_pid = static_cast<DWORD>(std::strtoul(__argv[1], nullptr, 10));
    g_core = reinterpret_cast<HWND>(
        static_cast<std::uintptr_t>(std::strtoull(__argv[2], nullptr, 10)));
    g_core_files = reinterpret_cast<HWND>(
        static_cast<std::uintptr_t>(std::strtoull(__argv[3], nullptr, 10)));
    if (core_pid == 0 || g_core == nullptr || !IsWindow(g_core)) {
        LOG_ERR("the core's clipboard window %s does not exist", __argv[2]);
        return 1;
    }
    auto* core_log = new CoreLogOutputter(g_core_files);
    log.insert(core_log);

    // needed to put files on the clipboard
    HRESULT ole = OleInitialize(nullptr);
    if (FAILED(ole)) {
        LOG_ERR("cannot initialize OLE (0x%08lx)", static_cast<unsigned long>(ole));
        core_log->flush();
        return 1;
    }

    g_window = create_message_window(instance, kHelperWindowClass, &wnd_proc);
    if (g_window == nullptr || !start_file_thread(instance)) {
        core_log->flush();
        return 1;
    }
    if (!AddClipboardFormatListener(g_window)) {
        LOG_WARN("cannot watch the clipboard for changes (error %lu)", GetLastError());
    }

    std::thread watcher(watch_core, core_pid);
    watcher.detach();

    if (!send_to_core(kClipboardHelperHelloMagic,
                      encode_clipboard_helper_hello(
                          static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(g_window)),
                          GetCurrentProcessId(),
                          static_cast<std::uint64_t>(
                              reinterpret_cast<std::uintptr_t>(g_file_window))))) {
        LOG_WARN("the core did not acknowledge the clipboard helper");
    }
    LOG_INFO("clipboard helper running for process %lu", static_cast<unsigned long>(core_pid));

    // the contents that are on the clipboard now
    schedule_capture(kCaptureDelayMs);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // nobody can get the files anymore, so don't leave them on the clipboard
    if (g_on_clipboard != nullptr && OleIsCurrentClipboard(g_on_clipboard) == S_OK) {
        OleSetClipboard(nullptr);
    }
    // applications may still be reading files on other threads, so end without cleaning up
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
