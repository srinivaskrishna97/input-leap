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

#define INPUTLEAP_TEST_ENV

#include "test/mock/inputleap/MockScreen.h"
#include "test/mock/server/MockConfig.h"
#include "test/mock/server/MockPrimaryClient.h"
#include "test/global/TestEventQueue.h"
#include "inputleap/Clipboard.h"
#include "inputleap/ClipboardData.h"
#include "inputleap/ClipboardFiles.h"
#include "inputleap/IClipboard.h"
#include "server/Server.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// An application that pastes contents of another screen is frozen until it gets them or is told
// that they won't come. These tests check that the server always says so.

namespace inputleap {

using ::testing::_;
using ::testing::NiceMock;
using ::testing::Return;

// this computer's screen, which gets the files for a paste here
class ServerClipboardScreen : public NiceMock<MockScreen> {
public:
    std::vector<ClipboardFileChunkInfo> chunks;
    bool has_kept_file = false;

    bool getClipboardFile(std::uint64_t, std::uint32_t, fs::path& path,
                          std::uint64_t& size) const override
    {
        path = "kept";
        size = 10;
        return has_kept_file;
    }

    void clipboardFileChunk(const ClipboardFileChunkInfo& chunk) override
    {
        chunks.push_back(chunk);
    }
};

// a part of a file that somebody waits for won't come
struct UnavailableFilePart {
    ClipboardFileRequestInfo request;
    bool lost = false;
};

// what a screen gets when something is copied on another one, in order
struct ClipboardUpdate {
    ClipboardID id = 0;
    bool is_offer = false;
    bool file_parts = false;
    std::uint64_t hash = 0;
};

// remembers what a paste on this computer is told
class ServerClipboardPrimary : public NiceMock<MockPrimaryClient> {
public:
    int data_unavailable = 0;
    int file_unavailable = 0;
    std::vector<UnavailableFilePart> parts_unavailable;
    std::vector<ClipboardUpdate> updates;
    // what has been copied on this computer
    MarshalledClipboardPtr contents;

    void grabClipboard(ClipboardID) override { }
    void setClipboardDirty(ClipboardID, bool) override { }
    bool supportsClipboardOffers() const override { return true; }
    MarshalledClipboardPtr getClipboardData(ClipboardID) const override { return contents; }
    void setClipboardOffer(ClipboardID id, const ClipboardOffer& offer) override
    {
        updates.push_back({id, true, offer.file_parts, offer.hash});
    }
    void setClipboardData(ClipboardID id, const MarshalledClipboardPtr& data) override
    {
        updates.push_back({id, false, false, data->hash()});
    }
    void provideClipboardFilePartUnavailable(const ClipboardFileRequestInfo& request,
                                             bool lost) override
    {
        parts_unavailable.push_back({request, lost});
    }
    void provideClipboardUnavailable(ClipboardID, const ClipboardOffer&) override
    {
        ++data_unavailable;
    }
    void provideClipboardFileUnavailable(ClipboardID, std::uint64_t, std::uint32_t) override
    {
        ++file_unavailable;
    }
};

// another computer; remembers what the server asks it for and what it is sent
class ServerClipboardClient : public BaseClientProxy {
public:
    explicit ServerClipboardClient(const std::string& name) : BaseClientProxy(name) { }

    int data_requests = 0;
    int data_unavailable = 0;
    int files_provided = 0;
    int file_unavailable = 0;
    std::vector<ClipboardFileRequestInfo> file_requests;
    // the parts of files that it asked for
    std::vector<std::pair<ClipboardFileRequestInfo, std::string>> parts;
    std::vector<ClipboardFileRequestInfo> parts_from_disk;
    std::vector<UnavailableFilePart> parts_unavailable;
    std::vector<ClipboardUpdate> updates;
    // what has been copied there
    MarshalledClipboardPtr contents;

    bool supportsClipboardOffers() const override { return true; }
    bool supportsClipboardFiles() const override { return true; }
    MarshalledClipboardPtr getClipboardData(ClipboardID) const override { return contents; }
    void setClipboardOffer(ClipboardID id, const ClipboardOffer& offer) override
    {
        updates.push_back({id, true, offer.file_parts, offer.hash});
    }
    void setClipboardData(ClipboardID id, const MarshalledClipboardPtr& data) override
    {
        updates.push_back({id, false, false, data->hash()});
    }
    void provideClipboardFilePart(const ClipboardFileRequestInfo& request,
                                  std::string data) override
    {
        parts.emplace_back(request, std::move(data));
    }
    void provideClipboardFilePartUnavailable(const ClipboardFileRequestInfo& request,
                                             bool lost) override
    {
        parts_unavailable.push_back({request, lost});
    }
    void requestClipboardData(ClipboardID, const ClipboardOffer&) override { ++data_requests; }
    void provideClipboardUnavailable(ClipboardID, const ClipboardOffer&) override
    {
        ++data_unavailable;
    }
    void requestClipboardFile(const ClipboardFileRequestInfo& request) override
    {
        file_requests.push_back(request);
    }
    void provideClipboardFile(ClipboardID, const ClipboardFileRequestInfo& request,
                              const fs::path&, std::uint64_t) override
    {
        if (request.length != 0) {
            parts_from_disk.push_back(request);
        }
        else {
            ++files_provided;
        }
    }
    void provideClipboardFileUnavailable(ClipboardID, std::uint64_t, std::uint32_t) override
    {
        ++file_unavailable;
    }

    // the rest is not used by these tests
    const EventTarget* get_event_target() const override { return this; }
    bool getClipboard(ClipboardID, IClipboard*) const override { return false; }
    void getShape(std::int32_t& x, std::int32_t& y, std::int32_t& width,
                  std::int32_t& height) const override
    {
        x = 0;
        y = 0;
        width = 100;
        height = 100;
    }
    void getCursorPos(std::int32_t& x, std::int32_t& y) const override
    {
        x = 0;
        y = 0;
    }
    void enter(std::int32_t, std::int32_t, std::uint32_t, KeyModifierMask, bool) override { }
    bool leave() override { return true; }
    void setClipboard(ClipboardID, const IClipboard*) override { }
    void grabClipboard(ClipboardID) override { }
    void setClipboardDirty(ClipboardID, bool) override { }
    void keyDown(KeyID, KeyModifierMask, KeyButton) override { }
    void keyRepeat(KeyID, KeyModifierMask, std::int32_t, KeyButton) override { }
    void keyUp(KeyID, KeyModifierMask, KeyButton) override { }
    void mouseDown(ButtonID) override { }
    void mouseUp(ButtonID) override { }
    void mouseMove(std::int32_t, std::int32_t) override { }
    void mouseRelativeMove(std::int32_t, std::int32_t) override { }
    void mouseWheel(std::int32_t, std::int32_t) override { }
    void screensaver(bool) override { }
    void resetOptions() override { }
    void setOptions(const OptionsList&) override { }
    void sendDragInfo(std::uint32_t, const char*, size_t) override { }
    void file_chunk_sending(const FileChunk&) override { }
    IClientConnection& get_conn() const override { throw std::logic_error("no connection"); }
};

class ServerClipboardTests : public ::testing::Test {
public:
    ServerClipboardTests()
    {
        ON_CALL(config_, isScreen(_)).WillByDefault(Return(true));
        server_ = std::make_unique<Server>(config_, &primary_, &screen_, &events_, args_);
    }

    ~ServerClipboardTests() override
    {
        server_->setActive(&primary_);
        while (!clients_.empty()) {
            disconnect(clients_.back());
        }
        server_.reset();
    }

    ServerClipboardClient* connect(const std::string& name)
    {
        // the server deletes the client once it has disconnected
        auto* client = new ServerClipboardClient(name);
        clients_.push_back(client);
        server_->adoptClient(client);
        return client;
    }

    void disconnect(ServerClipboardClient* client)
    {
        clients_.erase(std::remove(clients_.begin(), clients_.end(), client), clients_.end());
        events_.add_event(EventType::CLIENT_PROXY_DISCONNECTED, client, nullptr,
                          Event::kDeliverImmediately);
    }

    // files are copied on the client, which offers them when the cursor leaves it
    void copy_files(ServerClipboardClient* client, std::uint64_t hash, bool file_parts = false)
    {
        grab(client);
        for (ClipboardID id = 0; id < kClipboardEnd; ++id) {
            offer_files(client, id, hash, file_parts);
        }
    }

    void grab(ServerClipboardClient* client)
    {
        for (ClipboardID id = 0; id < kClipboardEnd; ++id) {
            IScreen::ClipboardInfo grab;
            grab.m_id = id;
            grab.m_sequenceNumber = 0;
            send(EventType::CLIPBOARD_GRABBED, client, grab);
        }
    }

    void offer_files(ServerClipboardClient* client, ClipboardID id, std::uint64_t hash,
                     bool file_parts = false)
    {
        auto info = offer_info(id, hash);
        info.offer.file_parts = file_parts;
        send(EventType::CLIPBOARD_OFFERED, client, info);
    }

    // an application pastes: the list of the files is needed first, then each file
    void paste_list(const BaseClientProxy* where, std::uint64_t hash)
    {
        send(EventType::CLIPBOARD_DATA_REQUESTED, where, offer_info(kClipboardClipboard, hash));
    }

    void paste_file(const BaseClientProxy* where, std::uint64_t hash, std::uint32_t index)
    {
        ClipboardFileRequestInfo request;
        request.id = kClipboardClipboard;
        request.hash = hash;
        request.index = index;
        send(EventType::CLIPBOARD_FILE_REQUESTED, where, request);
    }

    // like Explorer does, which reads the files while it pastes them
    void paste_part(const BaseClientProxy* where, std::uint64_t hash, std::uint32_t index,
                    std::uint64_t offset, std::uint32_t length)
    {
        ClipboardFileRequestInfo request;
        request.id = kClipboardClipboard;
        request.hash = hash;
        request.index = index;
        request.offset = offset;
        request.length = length;
        send(EventType::CLIPBOARD_FILE_REQUESTED, where, request);
    }

    // a part of a file arrives from the client that has the file: in pieces, and then the end
    void send_part(ServerClipboardClient* from, std::uint64_t hash, std::uint32_t index,
                   std::uint64_t offset, const std::string& data)
    {
        ClipboardFileChunkInfo chunk;
        chunk.hash = hash;
        chunk.index = index;
        chunk.part = true;
        const std::size_t half = data.size() / 2;
        chunk.offset = offset;
        chunk.data = data.substr(0, half);
        send(EventType::CLIPBOARD_FILE_CHUNK, from, chunk);
        chunk.offset = offset + half;
        chunk.data = data.substr(half);
        send(EventType::CLIPBOARD_FILE_CHUNK, from, chunk);
        chunk.offset = offset + data.size();
        chunk.data.clear();
        chunk.complete = true;
        send(EventType::CLIPBOARD_FILE_CHUNK, from, chunk);
    }

    void refuse_part(ServerClipboardClient* from, std::uint64_t hash, std::uint32_t index,
                     std::uint64_t offset)
    {
        ClipboardFileChunkInfo chunk;
        chunk.hash = hash;
        chunk.index = index;
        chunk.offset = offset;
        chunk.part = true;
        chunk.unavailable = true;
        send(EventType::CLIPBOARD_FILE_CHUNK, from, chunk);
    }

    static MarshalledClipboardPtr list_of_files()
    {
        ClipboardFileList::Builder builder;
        EXPECT_TRUE(builder.add_file_size("large.bin", 5000000000ull));
        Clipboard clipboard;
        clipboard.open(0);
        clipboard.clear();
        clipboard.add(IClipboard::kFiles, builder.finish_listing());
        clipboard.close();
        return marshall_clipboard(clipboard);
    }

    static ClipboardOfferInfo offer_info(ClipboardID id, std::uint64_t hash)
    {
        ClipboardOfferInfo info;
        info.id = id;
        info.offer.formats = 1u << IClipboard::kFiles;
        // larger contents are not fetched before they are pasted
        info.offer.size = kClipboardEagerSize + 1;
        info.offer.hash = hash;
        return info;
    }

    template<class T>
    void send(EventType type, const BaseClientProxy* from, const T& info)
    {
        events_.add_event(type, from->get_event_target(), create_event_data<T>(info),
                          Event::kDeliverImmediately);
    }

    TestEventQueue events_;
    NiceMock<MockConfig> config_;
    ServerClipboardScreen screen_;
    ServerClipboardPrimary primary_;
    ServerArgs args_;
    std::unique_ptr<Server> server_;
    std::vector<ServerClipboardClient*> clients_;
};

TEST_F(ServerClipboardTests, paste_fails_at_once_if_the_owner_has_disconnected)
{
    auto* laptop = connect("laptop");
    copy_files(laptop, 1234);
    disconnect(laptop);

    paste_list(&primary_, 1234);
    EXPECT_EQ(primary_.data_unavailable, 1);

    // and again: nobody is left waiting
    paste_list(&primary_, 1234);
    EXPECT_EQ(primary_.data_unavailable, 2);
}

TEST_F(ServerClipboardTests, waiting_paste_is_told_that_the_owner_has_disconnected)
{
    auto* laptop = connect("laptop");
    copy_files(laptop, 1234);

    paste_list(&primary_, 1234);
    EXPECT_EQ(laptop->data_requests, 1);
    EXPECT_EQ(primary_.data_unavailable, 0);

    disconnect(laptop);
    EXPECT_EQ(primary_.data_unavailable, 1);
}

TEST_F(ServerClipboardTests, waiting_paste_of_a_file_is_told_that_the_owner_has_disconnected)
{
    auto* laptop = connect("laptop");
    auto* tablet = connect("tablet");
    copy_files(laptop, 1234);

    paste_file(&primary_, 1234, 3);
    paste_file(tablet, 1234, 4);
    ASSERT_EQ(laptop->file_requests.size(), 2u);
    EXPECT_EQ(laptop->file_requests[0].index, 3u);
    EXPECT_EQ(laptop->file_requests[1].index, 4u);
    EXPECT_TRUE(screen_.chunks.empty());
    EXPECT_EQ(tablet->file_unavailable, 0);

    disconnect(laptop);
    ASSERT_EQ(screen_.chunks.size(), 2u);
    EXPECT_TRUE(screen_.chunks[0].unavailable);
    EXPECT_EQ(screen_.chunks[0].hash, 1234u);
    EXPECT_EQ(screen_.chunks[0].index, 3u);
    EXPECT_EQ(tablet->file_unavailable, 1);

    // the files can be pasted once the owner is back
    laptop = connect("laptop");
    paste_file(&primary_, 1234, 3);
    paste_file(tablet, 1234, 4);
    EXPECT_EQ(laptop->file_requests.size(), 2u);
}

TEST_F(ServerClipboardTests, waiting_paste_of_a_file_is_told_that_the_owner_offers_something_else)
{
    auto* laptop = connect("laptop");
    copy_files(laptop, 1234);
    paste_file(&primary_, 1234, 0);
    ASSERT_EQ(laptop->file_requests.size(), 1u);

    // the client keeps sending the file if it is the other clipboard that changes
    offer_files(laptop, kClipboardSelection, 5678);
    EXPECT_TRUE(screen_.chunks.empty());

    offer_files(laptop, kClipboardClipboard, 5678);
    ASSERT_EQ(screen_.chunks.size(), 1u);
    EXPECT_TRUE(screen_.chunks[0].unavailable);
    EXPECT_EQ(screen_.chunks[0].hash, 1234u);

    // the new files are not mixed up with the old ones
    paste_file(&primary_, 5678, 0);
    ASSERT_EQ(laptop->file_requests.size(), 2u);
    EXPECT_EQ(laptop->file_requests[1].hash, 5678u);
}

TEST_F(ServerClipboardTests, paste_on_the_server_can_ask_for_a_file_again)
{
    auto* laptop = connect("laptop");
    auto* tablet = connect("tablet");
    copy_files(laptop, 1234);

    // a paste on this computer that gave up starts over
    paste_file(&primary_, 1234, 0);
    paste_file(&primary_, 1234, 0);
    EXPECT_EQ(laptop->file_requests.size(), 2u);

    // while a file is on its way for one client, it is not requested again for another
    paste_file(tablet, 1234, 1);
    paste_file(connect("phone"), 1234, 1);
    EXPECT_EQ(laptop->file_requests.size(), 3u);
}

TEST_F(ServerClipboardTests, paste_on_the_server_gets_a_file_kept_for_others_from_the_owner)
{
    auto* laptop = connect("laptop");
    auto* tablet = connect("tablet");
    copy_files(laptop, 1234);
    screen_.has_kept_file = true;

    // other clients are served from here
    paste_file(tablet, 1234, 0);
    EXPECT_EQ(tablet->files_provided, 1);
    EXPECT_TRUE(laptop->file_requests.empty());

    // a paste here takes the pieces as they arrive from the owner
    paste_file(&primary_, 1234, 0);
    EXPECT_EQ(laptop->file_requests.size(), 1u);

    // or fails at once
    disconnect(laptop);
    screen_.chunks.clear();
    paste_file(&primary_, 1234, 0);
    EXPECT_EQ(primary_.file_unavailable, 1);
}

TEST_F(ServerClipboardTests, part_of_a_file_comes_from_the_client_that_shares_it)
{
    auto* laptop = connect("laptop");
    copy_files(laptop, 1234, true);

    paste_part(&primary_, 1234, 3, 5000, 6);
    ASSERT_EQ(laptop->file_requests.size(), 1u);
    EXPECT_EQ(laptop->file_requests[0].hash, 1234u);
    EXPECT_EQ(laptop->file_requests[0].index, 3u);
    EXPECT_EQ(laptop->file_requests[0].offset, 5000u);
    EXPECT_EQ(laptop->file_requests[0].length, 6u);

    // a paste on this computer gets the pieces as they arrive
    send_part(laptop, 1234, 3, 5000, "abcdef");
    ASSERT_EQ(screen_.chunks.size(), 3u);
    EXPECT_EQ(screen_.chunks[0].offset, 5000u);
    EXPECT_EQ(screen_.chunks[0].data, "abc");
    EXPECT_TRUE(screen_.chunks[0].part);
    EXPECT_FALSE(screen_.chunks[0].complete);
    EXPECT_EQ(screen_.chunks[1].offset, 5003u);
    EXPECT_EQ(screen_.chunks[1].data, "def");
    EXPECT_TRUE(screen_.chunks[2].complete);

    // nobody has asked for more
    send_part(laptop, 1234, 3, 5000, "abcdef");
    EXPECT_EQ(screen_.chunks.size(), 3u);
}

TEST_F(ServerClipboardTests, parts_of_a_file_are_passed_on_to_the_clients_that_want_them)
{
    auto* laptop = connect("laptop");
    auto* tablet = connect("tablet");
    auto* phone = connect("phone");
    copy_files(laptop, 1234, true);

    // one part begins where the other one ends, and two clients paste the same file
    paste_part(tablet, 1234, 0, 0, 4);
    paste_part(phone, 1234, 0, 0, 4);
    paste_part(tablet, 1234, 0, 4, 4);
    ASSERT_EQ(laptop->file_requests.size(), 3u);

    send_part(laptop, 1234, 0, 0, "abcd");
    ASSERT_EQ(tablet->parts.size(), 1u);
    EXPECT_EQ(tablet->parts[0].first.offset, 0u);
    EXPECT_EQ(tablet->parts[0].first.length, 4u);
    EXPECT_EQ(tablet->parts[0].second, "abcd");
    EXPECT_TRUE(phone->parts.empty());

    send_part(laptop, 1234, 0, 0, "abcd");
    ASSERT_EQ(phone->parts.size(), 1u);
    EXPECT_EQ(phone->parts[0].second, "abcd");

    send_part(laptop, 1234, 0, 4, "efgh");
    ASSERT_EQ(tablet->parts.size(), 2u);
    EXPECT_EQ(tablet->parts[1].first.offset, 4u);
    EXPECT_EQ(tablet->parts[1].second, "efgh");
    EXPECT_EQ(phone->parts.size(), 1u);
    EXPECT_TRUE(screen_.chunks.empty());
}

TEST_F(ServerClipboardTests, parts_of_files_on_this_computer_are_read_from_disk)
{
    auto* laptop = connect("laptop");
    auto* tablet = connect("tablet");
    screen_.has_kept_file = true; // of 10 bytes
    paste_part(tablet, 1234, 0, 2, 8);
    ASSERT_EQ(tablet->parts_from_disk.size(), 1u);
    EXPECT_EQ(tablet->parts_from_disk[0].offset, 2u);
    EXPECT_EQ(tablet->parts_from_disk[0].length, 8u);
    EXPECT_TRUE(tablet->parts_unavailable.empty());

    // the file has become shorter since it was copied
    paste_part(tablet, 1234, 0, 3, 8);
    paste_part(tablet, 1234, 0, 11, 1);
    EXPECT_EQ(tablet->parts_from_disk.size(), 1u);
    ASSERT_EQ(tablet->parts_unavailable.size(), 2u);
    EXPECT_EQ(tablet->parts_unavailable[0].request.offset, 3u);
    EXPECT_FALSE(tablet->parts_unavailable[0].lost);
    EXPECT_TRUE(laptop->file_requests.empty());
}

TEST_F(ServerClipboardTests, waiting_part_is_told_that_the_owner_has_disconnected)
{
    auto* laptop = connect("laptop");
    auto* tablet = connect("tablet");
    copy_files(laptop, 1234, true);
    paste_part(&primary_, 1234, 3, 100, 10);
    paste_part(tablet, 1234, 4, 200, 10);
    EXPECT_TRUE(primary_.parts_unavailable.empty());
    EXPECT_TRUE(tablet->parts_unavailable.empty());

    disconnect(laptop);
    ASSERT_EQ(primary_.parts_unavailable.size(), 1u);
    EXPECT_EQ(primary_.parts_unavailable[0].request.hash, 1234u);
    EXPECT_EQ(primary_.parts_unavailable[0].request.index, 3u);
    EXPECT_EQ(primary_.parts_unavailable[0].request.offset, 100u);
    EXPECT_TRUE(primary_.parts_unavailable[0].lost);
    ASSERT_EQ(tablet->parts_unavailable.size(), 1u);
    EXPECT_EQ(tablet->parts_unavailable[0].request.index, 4u);
    EXPECT_TRUE(tablet->parts_unavailable[0].lost);

    // the next ones fail at once
    paste_part(&primary_, 1234, 3, 100, 10);
    ASSERT_EQ(primary_.parts_unavailable.size(), 2u);
    EXPECT_TRUE(primary_.parts_unavailable[1].lost);

    // the files can be pasted once the owner is back, also if it has not offered them again
    laptop = connect("laptop");
    paste_part(&primary_, 1234, 3, 100, 10);
    EXPECT_EQ(laptop->file_requests.size(), 1u);
    EXPECT_EQ(primary_.parts_unavailable.size(), 2u);
}

TEST_F(ServerClipboardTests, pasting_goes_on_after_something_else_has_been_copied)
{
    auto* laptop = connect("laptop");
    auto* tablet = connect("tablet");
    copy_files(laptop, 1234, true);
    paste_part(&primary_, 1234, 0, 0, 4);

    // there, and then on another computer
    copy_files(laptop, 5678, true);
    copy_files(tablet, 9999, true);
    send_part(laptop, 1234, 0, 0, "abcd");
    EXPECT_EQ(screen_.chunks.size(), 3u);
    paste_part(&primary_, 1234, 0, 4, 4);
    ASSERT_EQ(laptop->file_requests.size(), 2u);
    EXPECT_EQ(laptop->file_requests[1].hash, 1234u);
    EXPECT_TRUE(tablet->file_requests.empty());

    // each list belongs to the client that has shared it last
    paste_part(&primary_, 9999, 0, 0, 4);
    EXPECT_EQ(tablet->file_requests.size(), 1u);
    copy_files(laptop, 9999, true);
    paste_part(&primary_, 9999, 0, 0, 4);
    EXPECT_EQ(tablet->file_requests.size(), 1u);
    EXPECT_EQ(laptop->file_requests.size(), 3u);
    EXPECT_TRUE(primary_.parts_unavailable.empty());
}

TEST_F(ServerClipboardTests, part_that_the_owner_cannot_read_is_not_available)
{
    auto* laptop = connect("laptop");
    auto* tablet = connect("tablet");
    copy_files(laptop, 1234, true);
    paste_part(tablet, 1234, 0, 0, 4);
    paste_part(tablet, 1234, 1, 0, 4);
    paste_part(&primary_, 1234, 0, 0, 4);

    refuse_part(laptop, 1234, 0, 0);
    ASSERT_EQ(tablet->parts_unavailable.size(), 1u);
    EXPECT_EQ(tablet->parts_unavailable[0].request.index, 0u);
    EXPECT_FALSE(tablet->parts_unavailable[0].lost);

    // the others still come
    send_part(laptop, 1234, 1, 0, "abcd");
    ASSERT_EQ(tablet->parts.size(), 1u);
    EXPECT_EQ(tablet->parts[0].second, "abcd");
    refuse_part(laptop, 1234, 0, 0);
    ASSERT_EQ(screen_.chunks.size(), 1u);
    EXPECT_TRUE(screen_.chunks[0].unavailable);
    EXPECT_FALSE(screen_.chunks[0].lost);
}

TEST_F(ServerClipboardTests, part_for_a_client_that_has_gone_is_dropped)
{
    auto* laptop = connect("laptop");
    auto* tablet = connect("tablet");
    auto* phone = connect("phone");
    copy_files(laptop, 1234, true);
    paste_part(tablet, 1234, 0, 0, 4);
    paste_part(phone, 1234, 0, 0, 4);
    disconnect(tablet);

    // the first answer belongs to the one that has gone
    send_part(laptop, 1234, 0, 0, "abcd");
    EXPECT_TRUE(phone->parts.empty());
    send_part(laptop, 1234, 0, 0, "abcd");
    ASSERT_EQ(phone->parts.size(), 1u);
    EXPECT_EQ(phone->parts[0].second, "abcd");
}

TEST_F(ServerClipboardTests, parts_are_only_requested_from_clients_that_know_them)
{
    // an older version offers files without saying that they can be requested in parts
    auto* laptop = connect("laptop");
    copy_files(laptop, 1234);
    paste_part(&primary_, 1234, 0, 0, 4);
    EXPECT_TRUE(laptop->file_requests.empty());
    ASSERT_EQ(primary_.parts_unavailable.size(), 1u);
    EXPECT_FALSE(primary_.parts_unavailable[0].lost);

    // nobody has shared these
    paste_part(&primary_, 4321, 0, 0, 4);
    ASSERT_EQ(primary_.parts_unavailable.size(), 2u);
    EXPECT_FALSE(primary_.parts_unavailable[1].lost);

    // nor are parts requested that are as large as they like
    copy_files(laptop, 5678, true);
    paste_part(&primary_, 5678, 0, 0, kClipboardFilePartMaxSize + 1);
    EXPECT_TRUE(laptop->file_requests.empty());
    EXPECT_EQ(primary_.parts_unavailable.size(), 3u);
    paste_part(&primary_, 5678, 0, 0, kClipboardFilePartMaxSize);
    EXPECT_EQ(laptop->file_requests.size(), 1u);
}

TEST_F(ServerClipboardTests, files_of_a_client_are_offered_here_before_their_list)
{
    // only the offer tells whether they can be requested in parts
    auto* laptop = connect("laptop");
    laptop->contents = list_of_files();
    const std::uint64_t hash = laptop->contents->hash();
    grab(laptop);
    ClipboardOfferInfo info;
    info.offer = ClipboardOffer::describe(*laptop->contents);
    info.offer.file_parts = true;
    info.flags = kClipboardOfferDataFollows;
    send(EventType::CLIPBOARD_OFFERED, laptop, info);
    ASSERT_EQ(primary_.updates.size(), 1u);
    EXPECT_TRUE(primary_.updates[0].is_offer);
    EXPECT_TRUE(primary_.updates[0].file_parts);
    EXPECT_EQ(primary_.updates[0].hash, hash);

    IScreen::ClipboardInfo changed;
    changed.m_id = kClipboardClipboard;
    changed.m_sequenceNumber = 0;
    send(EventType::CLIPBOARD_CHANGED, laptop, changed);
    ASSERT_EQ(primary_.updates.size(), 3u);
    EXPECT_TRUE(primary_.updates[1].is_offer);
    EXPECT_TRUE(primary_.updates[1].file_parts);
    EXPECT_FALSE(primary_.updates[2].is_offer);
    EXPECT_EQ(primary_.updates[2].hash, hash);
}

TEST_F(ServerClipboardTests, files_of_this_computer_are_offered_to_a_client_before_their_list)
{
    auto* laptop = connect("laptop");
    server_->setActive(laptop);
    laptop->updates.clear();
    primary_.contents = list_of_files();
    const std::uint64_t hash = primary_.contents->hash();

    IScreen::ClipboardInfo changed;
    changed.m_id = kClipboardClipboard;
    changed.m_sequenceNumber = 0;
    send(EventType::CLIPBOARD_CHANGED, &primary_, changed);
    ASSERT_EQ(laptop->updates.size(), 2u);
    EXPECT_TRUE(laptop->updates[0].is_offer);
    EXPECT_TRUE(laptop->updates[0].file_parts);
    EXPECT_EQ(laptop->updates[0].hash, hash);
    EXPECT_FALSE(laptop->updates[1].is_offer);
    EXPECT_EQ(laptop->updates[1].hash, hash);

    // text needs no offer, as it comes along anyway
    Clipboard text;
    text.open(0);
    text.clear();
    text.add(IClipboard::kText, "text");
    text.close();
    primary_.contents = marshall_clipboard(text);
    laptop->updates.clear();
    send(EventType::CLIPBOARD_CHANGED, &primary_, changed);
    ASSERT_EQ(laptop->updates.size(), 1u);
    EXPECT_FALSE(laptop->updates[0].is_offer);
}

} // namespace inputleap
