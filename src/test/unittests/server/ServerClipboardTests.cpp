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
#include "inputleap/IClipboard.h"
#include "server/Server.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <string>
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

// remembers what a paste on this computer is told
class ServerClipboardPrimary : public NiceMock<MockPrimaryClient> {
public:
    int data_unavailable = 0;
    int file_unavailable = 0;

    void grabClipboard(ClipboardID) override { }
    void setClipboardDirty(ClipboardID, bool) override { }
    bool supportsClipboardOffers() const override { return true; }
    void setClipboardOffer(ClipboardID, const ClipboardOffer&) override { }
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

    bool supportsClipboardOffers() const override { return true; }
    bool supportsClipboardFiles() const override { return true; }
    void requestClipboardData(ClipboardID, const ClipboardOffer&) override { ++data_requests; }
    void provideClipboardUnavailable(ClipboardID, const ClipboardOffer&) override
    {
        ++data_unavailable;
    }
    void requestClipboardFile(const ClipboardFileRequestInfo& request) override
    {
        file_requests.push_back(request);
    }
    void provideClipboardFile(ClipboardID, const ClipboardFileRequestInfo&, const fs::path&,
                              std::uint64_t) override
    {
        ++files_provided;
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
    void copy_files(ServerClipboardClient* client, std::uint64_t hash)
    {
        for (ClipboardID id = 0; id < kClipboardEnd; ++id) {
            IScreen::ClipboardInfo grab;
            grab.m_id = id;
            grab.m_sequenceNumber = 0;
            send(EventType::CLIPBOARD_GRABBED, client, grab);
        }
        for (ClipboardID id = 0; id < kClipboardEnd; ++id) {
            offer_files(client, id, hash);
        }
    }

    void offer_files(ServerClipboardClient* client, ClipboardID id, std::uint64_t hash)
    {
        send(EventType::CLIPBOARD_OFFERED, client, offer_info(id, hash));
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

} // namespace inputleap
