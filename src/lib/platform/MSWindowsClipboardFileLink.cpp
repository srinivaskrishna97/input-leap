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

#include "platform/MSWindowsClipboardFileLink.h"

#include "inputleap/ClipboardHelperMessages.h"
#include "base/Log.h"

#include <algorithm>
#include <future>
#include <memory>
#include <utility>

namespace inputleap {

namespace {

const wchar_t* const kFileLinkClassName = L"InputLeapClipboardFiles";

const UINT kFileLinkMsgSend = WM_APP + 1;

// Pieces that belong together are sent in one message, up to this size.
const std::size_t kFileLinkMaxMessage = 1024 * 1024;

// The helper has a thread for these messages, so it is stuck if one takes that long.
const UINT kFileLinkTimeoutMs = 5000;

// The most text of the helper that goes into one line of the log.
const std::size_t kFileLinkMaxLogLine = 1500;

std::once_flag g_file_link_class_once;
ATOM g_file_link_class = 0;

} // namespace

MSWindowsClipboardFileLink::MSWindowsClipboardFileLink(RequestCallback request,
                                                       ProgressCallback progress) :
    request_{std::move(request)},
    progress_{std::move(progress)}
{
    auto started = std::make_shared<std::promise<bool>>();
    auto started_future = started->get_future();
    thread_ = std::thread([this, started]() {
        bool ok = create_window();
        started->set_value(ok);
        if (!ok) {
            return;
        }
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    });
    if (!started_future.get()) {
        LOG_WARN("failed to create the window for the contents of files");
    }
}

MSWindowsClipboardFileLink::~MSWindowsClipboardFileLink()
{
    if (window_ != nullptr) {
        PostMessageW(window_, WM_CLOSE, 0, 0);
    }
    if (thread_.joinable()) {
        thread_.join();
    }
}

bool MSWindowsClipboardFileLink::create_window()
{
    HINSTANCE instance = GetModuleHandleW(nullptr);
    std::call_once(g_file_link_class_once, [instance]() {
        WNDCLASSEXW window_class = {};
        window_class.cbSize = sizeof(window_class);
        window_class.lpfnWndProc = &MSWindowsClipboardFileLink::wnd_proc;
        window_class.hInstance = instance;
        window_class.lpszClassName = kFileLinkClassName;
        g_file_link_class = RegisterClassExW(&window_class);
    });
    if (g_file_link_class == 0) {
        return false;
    }

    // a message-only window is never shown and does not receive broadcast messages
    HWND window = CreateWindowExW(0, kFileLinkClassName, L"InputLeap clipboard files", 0,
                                  0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, this);
    if (window == nullptr) {
        return false;
    }
    // the helper usually has fewer privileges than this process
    if (!ChangeWindowMessageFilterEx(window, WM_COPYDATA, MSGFLT_ALLOW, nullptr)) {
        LOG_DEBUG("cannot allow messages of the clipboard helper (error %lu)", GetLastError());
    }
    window_ = window;
    return true;
}

LRESULT CALLBACK MSWindowsClipboardFileLink::wnd_proc(HWND hwnd, UINT msg, WPARAM wparam,
                                                      LPARAM lparam)
{
    if (msg == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* self = reinterpret_cast<MSWindowsClipboardFileLink*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self == nullptr) {
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
    return self->handle_message(hwnd, msg, wparam, lparam);
}

LRESULT MSWindowsClipboardFileLink::handle_message(HWND hwnd, UINT msg, WPARAM wparam,
                                                   LPARAM lparam)
{
    switch (msg) {
    case kFileLinkMsgSend:
        if (send_next()) {
            // by way of the message queue, so that this thread never looks as if it was stuck
            wake_up();
        }
        return 0;

    case WM_COPYDATA:
        return on_copy_data(reinterpret_cast<const COPYDATASTRUCT*>(lparam)) ? TRUE : FALSE;

    case WM_CLOSE:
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

bool MSWindowsClipboardFileLink::on_copy_data(const COPYDATASTRUCT* data)
{
    if (data == nullptr) {
        return false;
    }
    if (data->dwData == kClipboardHelperFileRequestMagic) {
        ClipboardFileRequestInfo request;
        if (!decode_clipboard_file_request(data->lpData, data->cbData, request)) {
            LOG_WARN("ignoring a malformed request from the clipboard helper");
            return false;
        }
        request.id = kClipboardClipboard;
        request_(request);
        return true;
    }
    if (data->dwData == kClipboardHelperProgressMagic) {
        ClipboardTransferProgress progress;
        if (!decode_clipboard_progress(data->lpData, data->cbData, progress)) {
            LOG_WARN("ignoring a malformed progress from the clipboard helper");
            return false;
        }
        progress_(progress);
        return true;
    }
    if (data->dwData == kClipboardHelperLogMagic && data->lpData != nullptr && data->cbData > 1) {
        const char* line = static_cast<const char*>(data->lpData);
        // the helper cannot write anything that only this process should
        const int level = (std::max)(static_cast<int>(kERROR), static_cast<int>(line[0]));
        const std::string text(line + 1, (std::min)(static_cast<std::size_t>(data->cbData - 1),
                                                    kFileLinkMaxLogLine));
        Log::getInstance()->print(static_cast<ELevel>((std::min)(level, static_cast<int>(kDEBUG5))),
                                  __FILE__, __LINE__, "clipboard helper: %s", text.c_str());
        return true;
    }
    return false;
}

void MSWindowsClipboardFileLink::set_helper(HWND window)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        helper_ = window;
        chunks_.clear();
        connected_changed_ = window != nullptr;
    }
    wake_up();
}

void MSWindowsClipboardFileLink::set_connected(bool connected)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        connected_ = connected;
        connected_changed_ = helper_ != nullptr;
        if (!connected) {
            // from before; what the helper needs is requested again once there is a connection
            chunks_.clear();
        }
    }
    wake_up();
}

void MSWindowsClipboardFileLink::send(ClipboardFileChunkInfo chunk)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (helper_ == nullptr) {
            return;
        }
        chunks_.push_back(std::move(chunk));
        if (chunks_.size() > 1) {
            // the thread has been woken up for the ones before
            return;
        }
    }
    wake_up();
}

void MSWindowsClipboardFileLink::wake_up()
{
    if (window_ != nullptr) {
        PostMessageW(window_, kFileLinkMsgSend, 0, 0);
    }
}

bool MSWindowsClipboardFileLink::send_next()
{
    HWND helper = nullptr;
    std::uint32_t magic = 0;
    std::string payload;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        helper = helper_;
        if (helper == nullptr) {
            return false;
        }
        if (connected_changed_) {
            connected_changed_ = false;
            magic = kClipboardHelperConnectedMagic;
            payload.assign(1, connected_ ? '\1' : '\0');
        }
        else if (!chunks_.empty()) {
            ClipboardFileChunkInfo chunk = std::move(chunks_.front());
            chunks_.pop_front();
            // what follows directly goes with it
            while (!chunks_.empty() && !chunk.unavailable && !chunks_.front().unavailable &&
                   chunks_.front().hash == chunk.hash && chunks_.front().index == chunk.index &&
                   chunks_.front().offset == chunk.offset + chunk.data.size() &&
                   chunk.data.size() + chunks_.front().data.size() <= kFileLinkMaxMessage) {
                chunk.data += chunks_.front().data;
                chunks_.pop_front();
            }
            magic = kClipboardHelperFileChunkMagic;
            payload = encode_clipboard_file_chunk(chunk);
        }
        else {
            return false;
        }
    }
    send_message(helper, magic, payload);

    std::lock_guard<std::mutex> lock(mutex_);
    return connected_changed_ || !chunks_.empty();
}

void MSWindowsClipboardFileLink::send_message(HWND helper, std::uint32_t magic,
                                              const std::string& payload)
{
    COPYDATASTRUCT data;
    data.dwData = magic;
    data.cbData = static_cast<DWORD>(payload.size());
    data.lpData = const_cast<char*>(payload.data());
    DWORD_PTR result = 0;
    // requests that the helper makes meanwhile are taken, or both would wait for each other
    if (!SendMessageTimeoutW(helper, WM_COPYDATA, reinterpret_cast<WPARAM>(window_),
                             reinterpret_cast<LPARAM>(&data), SMTO_NORMAL, kFileLinkTimeoutMs,
                             &result) ||
        result == 0) {
        LOG_WARN("the clipboard helper did not take a part of a file (error %lu)", GetLastError());
    }
}

} // namespace inputleap
