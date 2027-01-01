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

#include "platform/MSWindowsClipboard.h"
#include "platform/MSWindowsClipboardFileConverter.h"
#include "platform/MSWindowsLocalPeer.h"
#include "inputleap/Clipboard.h"
#include "inputleap/ClipboardData.h"
#include "base/Log.h"
#include "io/filesystem.h"

#include <rpc.h>
#include <shlobj.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

namespace inputleap {

namespace {

// Windows gives up on an application that has the clipboard open and waits for the data of a format
// after 30 seconds. The files keep arriving after that, so that the next paste gets them.
const std::chrono::seconds kClipboardOpenWaitLimit(28);

// how often an application's wait for files is reported
const std::chrono::milliseconds kLocalCopyProgressInterval(100);

const std::size_t kLocalCopyBlockSize = 1024 * 1024;

// the log tells how long reading a file has taken if at least this much of it was read
const std::uint64_t kReportedReadSize = 32 * 1024 * 1024;

UINT file_descriptors_format()
{
    static const UINT format = RegisterClipboardFormatW(L"FileGroupDescriptorW");
    return format;
}

UINT file_contents_format()
{
    static const UINT format = RegisterClipboardFormatW(L"FileContents");
    return format;
}

HGLOBAL global_copy(const void* data, std::size_t size)
{
    HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE, size);
    if (global == nullptr) {
        return nullptr;
    }
    void* memory = GlobalLock(global);
    if (memory == nullptr) {
        GlobalFree(global);
        return nullptr;
    }
    std::memcpy(memory, data, size);
    GlobalUnlock(global);
    return global;
}

// Explorer shows the text that belongs to these errors
HRESULT result_of(ClipboardFileReader::Result result)
{
    switch (result) {
    case ClipboardFileReader::Result::Ok:
        return S_OK;
    case ClipboardFileReader::Result::Lost:
        return HRESULT_FROM_WIN32(ERROR_NETNAME_DELETED);
    case ClipboardFileReader::Result::Unavailable:
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    case ClipboardFileReader::Result::TimedOut:
        return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    return E_FAIL;
}

const char* describe(ClipboardFileReader::Result result)
{
    switch (result) {
    case ClipboardFileReader::Result::Ok:
        return "ok";
    case ClipboardFileReader::Result::Lost:
        return "no connection to the screen that has it";
    case ClipboardFileReader::Result::Unavailable:
        return "the other screen cannot read it";
    case ClipboardFileReader::Result::TimedOut:
        return "nothing arrives anymore";
    }
    return "unknown";
}

// A time from IClipboard::kFileTimes, if it is one that Windows would show as such. Other systems
// count in another way.
bool to_file_time(std::uint64_t time, FILETIME& file_time)
{
    const std::uint64_t k1980 = 119600064000000000ull;
    const std::uint64_t k2200 = 189025920000000000ull;
    if (time < k1980 || time > k2200) {
        return false;
    }
    file_time.dwLowDateTime = static_cast<DWORD>(time & 0xffffffffu);
    file_time.dwHighDateTime = static_cast<DWORD>(time >> 32);
    return true;
}

// the path of an entry of the list as Windows writes it
std::wstring windows_path(const ClipboardFileEntry& entry)
{
    std::wstring path = fs::u8path(entry.path).wstring();
    std::replace(path.begin(), path.end(), L'/', L'\\');
    return path;
}

// The application that the current call is for.
struct Requester {
    unsigned long pid = 0;
    // Windows makes the call for an application that uses the clipboard without OLE. It keeps the
    // clipboard open until it has the data.
    bool clipboard_open = false;
};

Requester current_requester()
{
    Requester requester;
    unsigned long pid = 0;
    if (I_RpcBindingInqLocalClientPID(nullptr, &pid) == RPC_S_OK) {
        requester.pid = pid;
        return requester;
    }
    requester.clipboard_open = true;
    HWND window = GetOpenClipboardWindow();
    if (window != nullptr) {
        DWORD owner = 0;
        GetWindowThreadProcessId(window, &owner);
        requester.pid = owner;
    }
    return requester;
}

// The contents of a file, which arrive while they are being read.
class FileStream final : public ::IStream {
public:
    FileStream(std::shared_ptr<ClipboardFileReader> reader, std::uint32_t index,
               const ClipboardFileEntry& entry, const FILETIME& time, std::uint64_t position) :
        reader_{std::move(reader)},
        index_{index},
        entry_{entry},
        time_(time),
        position_{position}
    {
        if (FAILED(CoCreateFreeThreadedMarshaler(static_cast<::IStream*>(this), &marshaler_))) {
            marshaler_ = nullptr;
        }
        reader_->begin_use();
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override
    {
        if (object == nullptr) {
            return E_POINTER;
        }
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(ISequentialStream) ||
            iid == __uuidof(::IStream)) {
            *object = static_cast<::IStream*>(this);
            AddRef();
            return S_OK;
        }
        if (iid == __uuidof(IMarshal) && marshaler_ != nullptr) {
            return marshaler_->QueryInterface(iid, object);
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }

    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG references = --references_;
        if (references == 0) {
            delete this;
        }
        return references;
    }

    // ISequentialStream
    HRESULT STDMETHODCALLTYPE Read(void* buffer, ULONG size, ULONG* read) override
    {
        if (read != nullptr) {
            *read = 0;
        }
        if (buffer == nullptr) {
            return STG_E_INVALIDPOINTER;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto begin = std::chrono::steady_clock::now();
        if (total_ == 0) {
            first_read_ = begin;
        }
        std::size_t count = 0;
        auto result = reader_->read(index_, position_, static_cast<char*>(buffer), size, count);
        last_read_ = std::chrono::steady_clock::now();
        waited_ += last_read_ - begin;
        total_ += count;
        if (result != ClipboardFileReader::Result::Ok) {
            // never a part of what was asked for: that would look like the end of the file
            LOG_WARN("cannot read \"%s\" from another screen: %s", entry_.path.c_str(),
                     describe(result));
            return result_of(result);
        }
        position_ += count;
        if (read != nullptr) {
            *read = static_cast<ULONG>(count);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG*) override
    {
        return STG_E_ACCESSDENIED;
    }

    // IStream
    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER move, DWORD origin,
                                   ULARGE_INTEGER* position) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::int64_t start = 0;
        switch (origin) {
        case STREAM_SEEK_SET:
            break;
        case STREAM_SEEK_CUR:
            start = static_cast<std::int64_t>(position_);
            break;
        case STREAM_SEEK_END:
            start = static_cast<std::int64_t>(entry_.size);
            break;
        default:
            return STG_E_INVALIDFUNCTION;
        }
        std::int64_t target = start + move.QuadPart;
        if (target < 0) {
            return STG_E_INVALIDFUNCTION;
        }
        position_ = static_cast<std::uint64_t>(target);
        if (position != nullptr) {
            position->QuadPart = position_;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override { return STG_E_ACCESSDENIED; }

    HRESULT STDMETHODCALLTYPE CopyTo(::IStream* target, ULARGE_INTEGER size, ULARGE_INTEGER* read,
                                     ULARGE_INTEGER* written) override
    {
        if (target == nullptr) {
            return STG_E_INVALIDPOINTER;
        }
        std::vector<char> buffer(256 * 1024);
        std::uint64_t total = 0;
        HRESULT result = S_OK;
        while (total < size.QuadPart) {
            ULONG count = 0;
            auto wanted = static_cast<ULONG>((std::min)(static_cast<std::uint64_t>(buffer.size()),
                                                        size.QuadPart - total));
            result = Read(buffer.data(), wanted, &count);
            if (FAILED(result) || count == 0) {
                break;
            }
            ULONG taken = 0;
            result = target->Write(buffer.data(), count, &taken);
            if (FAILED(result)) {
                break;
            }
            total += count;
        }
        if (read != nullptr) {
            read->QuadPart = total;
        }
        if (written != nullptr) {
            written->QuadPart = total;
        }
        return result;
    }

    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Revert() override { return S_OK; }

    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override
    {
        return STG_E_INVALIDFUNCTION;
    }

    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override
    {
        return STG_E_INVALIDFUNCTION;
    }

    HRESULT STDMETHODCALLTYPE Stat(STATSTG* stat, DWORD flags) override
    {
        if (stat == nullptr) {
            return STG_E_INVALIDPOINTER;
        }
        std::memset(stat, 0, sizeof(*stat));
        stat->type = STGTY_STREAM;
        stat->cbSize.QuadPart = entry_.size;
        stat->mtime = time_;
        stat->grfMode = STGM_READ;
        if ((flags & STATFLAG_NONAME) == 0) {
            std::wstring name = fs::u8path(entry_.path).filename().wstring();
            std::size_t bytes = (name.size() + 1) * sizeof(wchar_t);
            stat->pwcsName = static_cast<wchar_t*>(CoTaskMemAlloc(bytes));
            if (stat->pwcsName == nullptr) {
                return E_OUTOFMEMORY;
            }
            std::memcpy(stat->pwcsName, name.c_str(), bytes);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Clone(::IStream** clone) override
    {
        if (clone == nullptr) {
            return STG_E_INVALIDPOINTER;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        *clone = new FileStream(reader_, index_, entry_, time_, position_);
        return S_OK;
    }

private:
    ~FileStream()
    {
        if (total_ >= kReportedReadSize) {
            using Seconds = std::chrono::duration<double>;
            LOG_INFO("%.0f MB of \"%s\" were read in %.1f s, %.1f s of that was waiting for the "
                     "other screen", static_cast<double>(total_) / 1e6, entry_.path.c_str(),
                     Seconds(last_read_ - first_read_).count(), Seconds(waited_).count());
        }
        reader_->end_use();
        if (marshaler_ != nullptr) {
            marshaler_->Release();
        }
    }

    std::atomic<ULONG> references_{1};
    IUnknown* marshaler_ = nullptr;
    const std::shared_ptr<ClipboardFileReader> reader_;
    const std::uint32_t index_;
    const ClipboardFileEntry entry_;
    const FILETIME time_;

    std::mutex mutex_;
    std::uint64_t position_;

    // how much has been read, and how long that took
    std::uint64_t total_ = 0;
    std::chrono::steady_clock::time_point first_read_;
    std::chrono::steady_clock::time_point last_read_;
    std::chrono::nanoseconds waited_{0};
};

} // namespace

// The files on this computer, for applications that cannot take them in another way.
struct MSWindowsClipboardFilesObject::LocalCopy {
    enum class State { None, Running, Done, Failed };

    std::mutex mutex;
    std::condition_variable changed;
    State state = State::None;
    fs::path directory;
    // counts the calls of give_up_waiting()
    unsigned int given_up = 0;
    // whether nobody needs the files anymore
    std::atomic<bool> cancelled{false};

    static bool write(LocalCopy& copy, ClipboardFileReader& reader, const ClipboardFileList& list,
                      const std::vector<std::uint64_t>& times, const fs::path& directory,
                      const ProgressCallback& progress);
};

bool MSWindowsClipboardFilesObject::LocalCopy::write(LocalCopy& copy, ClipboardFileReader& reader,
                                                     const ClipboardFileList& list,
                                                     const std::vector<std::uint64_t>& times,
                                                     const fs::path& directory,
                                                     const ProgressCallback& progress)
{
    ClipboardTransferProgress state;
    state.total = list.total_size();
    state.formats = 1u << IClipboard::kFiles;
    auto reported = std::chrono::steady_clock::now();
    std::vector<char> buffer(static_cast<std::size_t>(
        (std::min)(static_cast<std::uint64_t>(kLocalCopyBlockSize),
                   (std::max)(state.total, static_cast<std::uint64_t>(1)))));

    std::error_code ec;
    fs::create_directories(directory, ec);
    for (std::size_t index = 0; index < list.entries().size(); ++index) {
        const ClipboardFileEntry& entry = list.entries()[index];
        const fs::path target = directory / fs::u8path(entry.path);
        fs::create_directories(entry.is_directory ? target : target.parent_path(), ec);
        if (ec) {
            LOG_WARN("cannot create a folder for \"%s\" from another screen: %s",
                     entry.path.c_str(), ec.message().c_str());
            return false;
        }
        if (entry.is_directory) {
            continue;
        }

        std::ofstream stream;
        open_utf8_path(stream, target, std::ios::out | std::ios::binary | std::ios::trunc);
        std::uint64_t offset = 0;
        while (stream && offset < entry.size) {
            if (copy.cancelled) {
                return false;
            }
            std::size_t count = 0;
            auto result = reader.read(static_cast<std::uint32_t>(index), offset, buffer.data(),
                                      buffer.size(), count);
            if (result != ClipboardFileReader::Result::Ok) {
                LOG_WARN("cannot read \"%s\" from another screen: %s", entry.path.c_str(),
                         describe(result));
                return false;
            }
            stream.write(buffer.data(), static_cast<std::streamsize>(count));
            offset += count;
            state.received += count;

            auto now = std::chrono::steady_clock::now();
            if (progress && now - reported >= kLocalCopyProgressInterval) {
                reported = now;
                progress(state);
            }
        }
        stream.close();
        if (!stream) {
            LOG_WARN("cannot write the file \"%s\" from another screen", entry.path.c_str());
            return false;
        }

        FILETIME unused;
        if (index < times.size() && to_file_time(times[index], unused)) {
            // the files keep the date that they have on the other screen, if possible
            fs::last_write_time(target, fs::file_time_type(fs::file_time_type::duration(
                                            static_cast<std::int64_t>(times[index]))), ec);
        }
    }
    return true;
}

MSWindowsClipboardFilesObject::MSWindowsClipboardFilesObject() :
    local_copy_{std::make_shared<LocalCopy>()}
{
    denied_ = [](unsigned long pid) {
        return looks_at_files_without_paste(MSWindowsLocalPeer::program_name(pid));
    };
    if (FAILED(CoCreateFreeThreadedMarshaler(static_cast<IDataObject*>(this), &marshaler_))) {
        marshaler_ = nullptr;
    }
}

MSWindowsClipboardFilesObject::~MSWindowsClipboardFilesObject()
{
    local_copy_->cancelled = true;
    if (marshaler_ != nullptr) {
        marshaler_->Release();
    }
}

MSWindowsClipboardFilesObject*
MSWindowsClipboardFilesObject::create(std::uint64_t hash, const std::string& contents,
                                      ClipboardFileReader::Requester requester,
                                      ProgressCallback progress)
{
    // 0 if the contents are malformed
    const std::uint32_t formats = marshalled_clipboard_formats(contents);
    if ((formats & (1u << IClipboard::kFiles)) == 0) {
        LOG_DEBUG("there is no list of files to offer");
        return nullptr;
    }
    Clipboard clipboard;
    clipboard.unmarshall(contents, 0);
    std::string listing;
    std::string times;
    if (clipboard.open(0)) {
        listing = clipboard.get(IClipboard::kFiles);
        times = clipboard.get(IClipboard::kFileTimes);
        clipboard.close();
    }

    ClipboardFileList list;
    if (!list.parse(listing) || list.has_contents() || list.entries().empty()) {
        LOG_DEBUG("there are no files to offer");
        return nullptr;
    }
    std::vector<std::uint64_t> sizes;
    for (const auto& entry : list.entries()) {
        if (windows_path(entry).size() >= MAX_PATH) {
            LOG_DEBUG("the path \"%s\" is too long to offer the files", entry.path.c_str());
            return nullptr;
        }
        sizes.push_back(entry.is_directory ? 0 : entry.size);
    }

    auto* object = new MSWindowsClipboardFilesObject();
    object->contents_ = contents;
    object->times_ = parse_clipboard_file_times(times, list.entries().size());
    object->listing_ = std::move(listing);
    object->list_ = std::move(list);
    object->reader_ = std::make_shared<ClipboardFileReader>(hash, std::move(sizes),
                                                            std::move(requester));
    object->progress_ = std::move(progress);

    auto offer = [object](UINT format, DWORD medium) {
        FORMATETC entry = {};
        entry.cfFormat = static_cast<CLIPFORMAT>(format);
        entry.dwAspect = DVASPECT_CONTENT;
        entry.lindex = -1;
        entry.tymed = medium;
        if (format != 0) {
            object->offered_.push_back(entry);
        }
    };
    offer(file_descriptors_format(), TYMED_HGLOBAL);
    offer(file_contents_format(), TYMED_ISTREAM);
    offer(MSWindowsClipboard::preferredDropEffectFormat(), TYMED_HGLOBAL);
    offer(MSWindowsClipboard::getOwnershipFormat(), TYMED_HGLOBAL);
    MSWindowsClipboard converters(nullptr);
    for (int format = 0; format < IClipboard::kNumFormats; ++format) {
        if (format != IClipboard::kFiles && (formats & (1u << format)) != 0) {
            offer(converters.getWin32Format(static_cast<IClipboard::EFormat>(format)),
                  TYMED_HGLOBAL);
        }
    }
    // after everything else, see above
    offer(CF_HDROP, TYMED_HGLOBAL);
    return object;
}

void MSWindowsClipboardFilesObject::give_up_waiting()
{
    std::lock_guard<std::mutex> lock(local_copy_->mutex);
    ++local_copy_->given_up;
    local_copy_->changed.notify_all();
}

bool MSWindowsClipboardFilesObject::looks_at_files_without_paste(const std::string& program)
{
    // The windows of Explorer do as soon as they have shown their ribbon. Among the services of
    // Windows is the clipboard history.
    return _stricmp(program.c_str(), "explorer.exe") == 0 ||
           _stricmp(program.c_str(), "svchost.exe") == 0;
}

void MSWindowsClipboardFilesObject::set_drop_list_filter(std::function<bool(unsigned long)> denied)
{
    denied_ = std::move(denied);
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::QueryInterface(REFIID iid, void** object)
{
    if (object == nullptr) {
        return E_POINTER;
    }
    *object = nullptr;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IDataObject)) {
        *object = static_cast<IDataObject*>(this);
    }
    else if (iid == __uuidof(IDataObjectAsyncCapability)) {
        *object = static_cast<IDataObjectAsyncCapability*>(this);
    }
    else if (iid == __uuidof(IMarshal) && marshaler_ != nullptr) {
        return marshaler_->QueryInterface(iid, object);
    }
    else {
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

ULONG STDMETHODCALLTYPE MSWindowsClipboardFilesObject::AddRef()
{
    return ++references_;
}

ULONG STDMETHODCALLTYPE MSWindowsClipboardFilesObject::Release()
{
    ULONG references = --references_;
    if (references == 0) {
        delete this;
    }
    return references;
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::QueryGetData(FORMATETC* wanted)
{
    if (wanted == nullptr) {
        return E_INVALIDARG;
    }
    HRESULT result = DV_E_FORMATETC;
    for (const FORMATETC& offered : offered_) {
        if (offered.cfFormat == wanted->cfFormat) {
            if (wanted->dwAspect != DVASPECT_CONTENT) {
                return DV_E_DVASPECT;
            }
            if ((offered.tymed & wanted->tymed) != 0) {
                return S_OK;
            }
            result = DV_E_TYMED;
        }
    }
    return result;
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::GetData(FORMATETC* wanted,
                                                                 STGMEDIUM* medium)
{
    if (wanted == nullptr || medium == nullptr) {
        return E_INVALIDARG;
    }
    std::memset(medium, 0, sizeof(*medium));
    HRESULT result = QueryGetData(wanted);
    if (FAILED(result)) {
        return result;
    }

    const UINT format = wanted->cfFormat;
    if (format == file_contents_format()) {
        return file_contents(wanted->lindex, medium);
    }

    HGLOBAL global = nullptr;
    if (format == file_descriptors_format()) {
        LOG_INFO("%s takes the list of the files on the clipboard",
                 MSWindowsLocalPeer::program_name(current_requester().pid).c_str());
        global = file_descriptors();
    }
    else if (format == CF_HDROP) {
        result = drop_list(global);
        if (FAILED(result)) {
            return result;
        }
    }
    else if (format == MSWindowsClipboard::preferredDropEffectFormat()) {
        // the files are copied, not moved
        const DWORD effect = DROPEFFECT_COPY;
        global = global_copy(&effect, sizeof(effect));
    }
    else if (format == MSWindowsClipboard::getOwnershipFormat()) {
        const char marker = 0;
        global = global_copy(&marker, sizeof(marker));
    }
    else {
        global = other_format(format);
    }
    if (global == nullptr) {
        return E_OUTOFMEMORY;
    }
    medium->tymed = TYMED_HGLOBAL;
    medium->hGlobal = global;
    return S_OK;
}

HGLOBAL MSWindowsClipboardFilesObject::file_descriptors() const
{
    const auto& entries = list_.entries();
    const std::size_t size = offsetof(FILEGROUPDESCRIPTORW, fgd) +
                             entries.size() * sizeof(FILEDESCRIPTORW);
    HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size);
    if (global == nullptr) {
        return nullptr;
    }
    auto* group = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(global));
    if (group == nullptr) {
        GlobalFree(global);
        return nullptr;
    }
    group->cItems = static_cast<UINT>(entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const ClipboardFileEntry& entry = entries[i];
        FILEDESCRIPTORW& file = group->fgd[i];
        // FD_PROGRESSUI makes Explorer show how far it is
        file.dwFlags = FD_UNICODE | FD_ATTRIBUTES | FD_PROGRESSUI;
        file.dwFileAttributes = entry.is_directory ? FILE_ATTRIBUTE_DIRECTORY
                                                   : FILE_ATTRIBUTE_NORMAL;
        if (!entry.is_directory) {
            file.dwFlags |= FD_FILESIZE;
            file.nFileSizeLow = static_cast<DWORD>(entry.size & 0xffffffffu);
            file.nFileSizeHigh = static_cast<DWORD>(entry.size >> 32);
        }
        if (i < times_.size() && to_file_time(times_[i], file.ftLastWriteTime)) {
            file.dwFlags |= FD_WRITESTIME;
        }
        // the length has been checked in create()
        std::wstring path = windows_path(entry);
        std::memcpy(file.cFileName, path.c_str(), (path.size() + 1) * sizeof(wchar_t));
    }
    GlobalUnlock(global);
    return global;
}

HRESULT MSWindowsClipboardFilesObject::file_contents(LONG index, STGMEDIUM* medium) const
{
    const auto& entries = list_.entries();
    if (index == -1 && entries.size() == 1) {
        index = 0;
    }
    if (index < 0 || static_cast<std::size_t>(index) >= entries.size() ||
        entries[static_cast<std::size_t>(index)].is_directory) {
        return DV_E_LINDEX;
    }
    const auto position = static_cast<std::size_t>(index);
    FILETIME time = {};
    if (position < times_.size()) {
        to_file_time(times_[position], time);
    }
    medium->tymed = TYMED_ISTREAM;
    medium->pstm = new FileStream(reader_, static_cast<std::uint32_t>(index), entries[position],
                                  time, 0);
    return S_OK;
}

HGLOBAL MSWindowsClipboardFilesObject::other_format(UINT win32_format) const
{
    MSWindowsClipboard converters(nullptr);
    IClipboard::EFormat format;
    if (!converters.getFormatForWin32(win32_format, format)) {
        return nullptr;
    }
    Clipboard clipboard;
    clipboard.unmarshall(contents_, 0);
    HGLOBAL global = nullptr;
    if (clipboard.open(0)) {
        if (clipboard.has(format)) {
            global = converters.convertToWin32(format, clipboard.get(format));
        }
        clipboard.close();
    }
    return global;
}

HRESULT MSWindowsClipboardFilesObject::drop_list(HGLOBAL& list)
{
    const Requester requester = current_requester();
    if (denied_(requester.pid)) {
        return DV_E_FORMATETC;
    }
    LOG_INFO("%s (process %lu) wants %s from another screen as files on this computer",
             MSWindowsLocalPeer::program_name(requester.pid).c_str(), requester.pid,
             describe_clipboard_files(list_).c_str());
    if (!wait_for_local_copy(requester.clipboard_open)) {
        return DV_E_FORMATETC;
    }
    list = MSWindowsClipboardFileConverter().fromIClipboard(listing_);
    return list != nullptr ? S_OK : E_OUTOFMEMORY;
}

bool MSWindowsClipboardFilesObject::wait_for_local_copy(bool clipboard_open)
{
    std::unique_lock<std::mutex> lock(local_copy_->mutex);
    if (local_copy_->state == LocalCopy::State::Done) {
        std::error_code ec;
        if (fs::is_directory(local_copy_->directory, ec)) {
            return true;
        }
        // only the latest few directories are kept
        local_copy_->state = LocalCopy::State::None;
    }
    if (local_copy_->state != LocalCopy::State::Running) {
        local_copy_->state = LocalCopy::State::Running;
        auto write_files = [copy = local_copy_, reader = reader_, list = list_, times = times_,
                            listing = listing_, progress = progress_]() {
            const fs::path directory = MSWindowsClipboardFileConverter::new_received_directory();
            reader->begin_use();
            bool ok = LocalCopy::write(*copy, *reader, list, times, directory, progress);
            reader->end_use();
            if (ok) {
                MSWindowsClipboardFileConverter::register_received_files(listing, directory);
            }
            else {
                std::error_code ec;
                fs::remove_all(directory, ec);
            }
            if (progress) {
                ClipboardTransferProgress state;
                state.state = ok ? ClipboardTransferProgress::State::Completed
                                 : ClipboardTransferProgress::State::Failed;
                state.total = list.total_size();
                state.received = ok ? state.total : 0;
                state.formats = 1u << IClipboard::kFiles;
                progress(state);
            }
            std::lock_guard<std::mutex> guard(copy->mutex);
            copy->directory = directory;
            copy->state = ok ? LocalCopy::State::Done : LocalCopy::State::Failed;
            copy->changed.notify_all();
        };
        try {
            std::thread(write_files).detach();
        }
        catch (const std::system_error& error) {
            LOG_WARN("cannot start to write the files from another screen: %s", error.what());
            local_copy_->state = LocalCopy::State::Failed;
        }
    }

    const unsigned int given_up = local_copy_->given_up;
    auto over = [this, clipboard_open, given_up]() {
        return local_copy_->state != LocalCopy::State::Running ||
               (clipboard_open && local_copy_->given_up != given_up);
    };
    if (!clipboard_open) {
        // the copy ends in any case, as the reader gives up when nothing arrives anymore
        local_copy_->changed.wait(lock, over);
    }
    else if (!local_copy_->changed.wait_for(lock, kClipboardOpenWaitLimit, over)) {
        LOG_WARN("the files from another screen take longer than Windows waits for them; "
                 "they can be pasted when they are here");
    }
    return local_copy_->state == LocalCopy::State::Done;
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::GetDataHere(FORMATETC*, STGMEDIUM*)
{
    return E_NOTIMPL;
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::GetCanonicalFormatEtc(FORMATETC* in,
                                                                               FORMATETC* out)
{
    if (in == nullptr || out == nullptr) {
        return E_INVALIDARG;
    }
    *out = *in;
    out->ptd = nullptr;
    return DATA_S_SAMEFORMATETC;
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::SetData(FORMATETC*, STGMEDIUM*, BOOL)
{
    // Explorer reports here what it did with the files, which does not matter
    return E_NOTIMPL;
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::EnumFormatEtc(DWORD direction,
                                                                       IEnumFORMATETC** formats)
{
    if (formats == nullptr) {
        return E_INVALIDARG;
    }
    *formats = nullptr;
    if (direction != DATADIR_GET) {
        return E_NOTIMPL;
    }
    return SHCreateStdEnumFmtEtc(static_cast<UINT>(offered_.size()), offered_.data(), formats);
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::DAdvise(FORMATETC*, DWORD, IAdviseSink*,
                                                                 DWORD*)
{
    return OLE_E_ADVISENOTSUPPORTED;
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::DUnadvise(DWORD)
{
    return OLE_E_ADVISENOTSUPPORTED;
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::EnumDAdvise(IEnumSTATDATA** connections)
{
    if (connections != nullptr) {
        *connections = nullptr;
    }
    return OLE_E_ADVISENOTSUPPORTED;
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::SetAsyncMode(BOOL)
{
    return S_OK;
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::GetAsyncMode(BOOL* async)
{
    if (async == nullptr) {
        return E_INVALIDARG;
    }
    *async = VARIANT_TRUE;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::StartOperation(IBindCtx*)
{
    LOG_INFO("%s is pasting %s from another screen",
             MSWindowsLocalPeer::program_name(current_requester().pid).c_str(),
             describe_clipboard_files(list_).c_str());
    ++operations_;
    // keeps what has been fetched for the next file while there is no stream between two files
    reader_->begin_use();
    return S_OK;
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::InOperation(BOOL* in_operation)
{
    if (in_operation == nullptr) {
        return E_INVALIDARG;
    }
    *in_operation = operations_ > 0 ? VARIANT_TRUE : VARIANT_FALSE;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE MSWindowsClipboardFilesObject::EndOperation(HRESULT result, IBindCtx*,
                                                                      DWORD)
{
    LOG_INFO("pasting %s from another screen ended with 0x%08lx",
             describe_clipboard_files(list_).c_str(), static_cast<unsigned long>(result));
    int operations = operations_;
    while (operations > 0 && !operations_.compare_exchange_weak(operations, operations - 1)) {
    }
    if (operations > 0) {
        reader_->end_use();
    }
    return S_OK;
}

} // namespace inputleap
