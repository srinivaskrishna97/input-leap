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

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace inputleap {

/*! The core's end of the line on which the clipboard helper gets the contents of files.

    The helper puts the files of other screens on the clipboard before their contents are here, see
    ClipboardHelperMessages.h, and asks for parts of them when they are pasted. This class takes the
    requests and sends what arrives to the helper. It has a window and a thread of its own, so
    neither input nor the rest of the clipboard ever waits for the helper.

    All functions can be called from any thread. The callbacks are called on the thread of this class.
*/
class MSWindowsClipboardFileLink {
public:
    using RequestCallback = std::function<void(const ClipboardFileRequestInfo&)>;
    using ProgressCallback = std::function<void(const ClipboardTransferProgress&)>;

    MSWindowsClipboardFileLink(RequestCallback request, ProgressCallback progress);
    ~MSWindowsClipboardFileLink();

    MSWindowsClipboardFileLink(const MSWindowsClipboardFileLink&) = delete;
    MSWindowsClipboardFileLink& operator=(const MSWindowsClipboardFileLink&) = delete;

    /// The window that takes the messages of the helper, or nullptr if it could not be created.
    HWND window() const { return window_; }

    /// Sets the window of the helper that takes the contents of files, or nullptr if there is none.
    void set_helper(HWND window);

    /// Tells the helper whether there is a connection to the screens that have the files.
    void set_connected(bool connected);

    /// Sends a piece of a file to the helper.
    void send(ClipboardFileChunkInfo chunk);

private:
    bool create_window();
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
    bool on_copy_data(const COPYDATASTRUCT* data);

    void wake_up();
    // sends the next message to the helper; returns whether there are more
    bool send_next();
    void send_message(HWND helper, std::uint32_t magic, const std::string& payload);

    RequestCallback request_;
    ProgressCallback progress_;

    std::thread thread_;
    HWND window_ = nullptr;

    // state shared between the threads
    std::mutex mutex_;
    HWND helper_ = nullptr;
    std::deque<ClipboardFileChunkInfo> chunks_;
    bool connected_ = false;
    // whether the helper still has to be told about the connection
    bool connected_changed_ = false;
};

} // namespace inputleap
