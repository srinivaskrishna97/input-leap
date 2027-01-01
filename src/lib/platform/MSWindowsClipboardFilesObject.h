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

#include "inputleap/ClipboardFileReader.h"
#include "inputleap/ClipboardFiles.h"
#include "inputleap/clipboard_types.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <ole2.h>
#include <shldisp.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace inputleap {

/*! Files of another screen for the clipboard of this computer, to be put there with
    OleSetClipboard().

    The files are not here yet. The object offers them like Remote Desktop and mail programs do:
    the format FileGroupDescriptorW lists them, and FileContents has a stream for each of them, which
    gets the contents from the other screen while the application reads them (see
    ClipboardFileReader). Nothing is transferred before somebody pastes, a paste may take as long as
    it needs, and Explorer shows how far it is and lets the user cancel it.

    Applications that cannot handle that ask for CF_HDROP, a list of files on this computer. The files
    are then written to a directory first, while the application waits. Explorer looks at that format
    whenever the clipboard changes, without anybody pasting, so it doesn't get it. It uses the other
    formats then, but only because CF_HDROP is the last one that the object lists.

    What else the contents have is offered as well.

    All functions can be called from any thread, also while other calls are waiting: calls from other
    processes come on threads that Windows has for them, because the object uses the free-threaded
    marshaler.
*/
class MSWindowsClipboardFilesObject final : public IDataObject,
                                            public IDataObjectAsyncCapability {
public:
    /// Told about the progress of files that an application waits for. Called on any thread.
    using ProgressCallback = std::function<void(const ClipboardTransferProgress&)>;

    /*! Returns a new object with one reference, or nullptr if the contents don't list any files or
        if the files cannot be offered in this way.

        \p hash identifies the contents towards the other screen, \p contents are the marshalled
        contents, and \p requester asks for parts of the files. */
    static MSWindowsClipboardFilesObject* create(std::uint64_t hash, const std::string& contents,
                                                 ClipboardFileReader::Requester requester,
                                                 ProgressCallback progress);

    /// Takes what arrives of the files.
    const std::shared_ptr<ClipboardFileReader>& reader() const { return reader_; }

    /*! Ends the calls that wait for files on behalf of an application that keeps the clipboard open
        meanwhile, so that the clipboard can be used for something else. */
    void give_up_waiting();

    /// Whether a program looks at files on the clipboard without anybody pasting them.
    static bool looks_at_files_without_paste(const std::string& program);

    /// Replaces the check that decides, by the process id, who does not get CF_HDROP. For tests.
    void set_drop_list_filter(std::function<bool(unsigned long)> denied);

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IDataObject
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* wanted, STGMEDIUM* medium) override;
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC* wanted, STGMEDIUM* medium) override;
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* wanted) override;
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC* in, FORMATETC* out) override;
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC* format, STGMEDIUM* medium, BOOL release) override;
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC** formats) override;
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC* format, DWORD flags, IAdviseSink* sink,
                                      DWORD* connection) override;
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD connection) override;
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA** connections) override;

    // IDataObjectAsyncCapability, which lets Explorer copy in the background
    HRESULT STDMETHODCALLTYPE SetAsyncMode(BOOL async) override;
    HRESULT STDMETHODCALLTYPE GetAsyncMode(BOOL* async) override;
    HRESULT STDMETHODCALLTYPE StartOperation(IBindCtx* reserved) override;
    HRESULT STDMETHODCALLTYPE InOperation(BOOL* in_operation) override;
    HRESULT STDMETHODCALLTYPE EndOperation(HRESULT result, IBindCtx* reserved,
                                           DWORD effects) override;

private:
    struct LocalCopy;

    MSWindowsClipboardFilesObject();
    ~MSWindowsClipboardFilesObject();
    MSWindowsClipboardFilesObject(const MSWindowsClipboardFilesObject&) = delete;
    MSWindowsClipboardFilesObject& operator=(const MSWindowsClipboardFilesObject&) = delete;

    HGLOBAL file_descriptors() const;
    HRESULT file_contents(LONG index, STGMEDIUM* medium) const;
    HRESULT drop_list(HGLOBAL& list);
    HGLOBAL other_format(UINT win32_format) const;
    bool wait_for_local_copy(bool clipboard_open);

    std::atomic<ULONG> references_{1};
    IUnknown* marshaler_ = nullptr;

    std::string contents_;                  // marshalled
    std::string listing_;                   // IClipboard::kFiles
    ClipboardFileList list_;
    std::vector<std::uint64_t> times_;      // empty if they are not known
    std::shared_ptr<ClipboardFileReader> reader_;
    ProgressCallback progress_;
    std::vector<FORMATETC> offered_;
    std::function<bool(unsigned long)> denied_;

    // shared with the thread that writes the files, which may outlive the object
    std::shared_ptr<LocalCopy> local_copy_;

    // how many copies Explorer is making in the background
    std::atomic<int> operations_{0};
};

} // namespace inputleap
