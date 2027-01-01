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

#include "inputleap/ClipboardFileReader.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace inputleap {

namespace {

const std::uint64_t kHash = 0x1234567812345678ull;

} // namespace

// The other screen: remembers what it is asked for and answers when the test says so.
class ClipboardFileReaderTests : public ::testing::Test {
public:
    using Result = ClipboardFileReader::Result;

    static ClipboardFileReaderLimits small_limits()
    {
        ClipboardFileReaderLimits limits;
        limits.part_size = 100;
        limits.read_ahead = 300;
        limits.open_parts = 8;
        limits.kept = 1000;
        limits.patience = std::chrono::seconds(10);
        return limits;
    }

    void create(const std::vector<std::string>& files,
                const ClipboardFileReaderLimits& limits = small_limits())
    {
        files_ = files;
        std::vector<std::uint64_t> sizes;
        for (const auto& file : files) {
            sizes.push_back(file.size());
        }
        reader_ = std::make_unique<ClipboardFileReader>(
            kHash, sizes, [this](const ClipboardFileRequestInfo& request) {
                std::lock_guard<std::mutex> lock(mutex_);
                requests_.push_back(request);
                ++request_count_;
            }, limits);
    }

    static std::string contents(std::size_t size, int seed)
    {
        std::string data(size, '\0');
        for (std::size_t i = 0; i < size; ++i) {
            data[i] = static_cast<char>((i * 31 + i / 256 + seed) & 0xff);
        }
        return data;
    }

    std::vector<ClipboardFileRequestInfo> take_requests()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<ClipboardFileRequestInfo> requests;
        requests.swap(requests_);
        return requests;
    }

    // sends a part in pieces, and then the end of it, as the connection does
    void answer(const ClipboardFileRequestInfo& request, std::size_t piece_size = 40)
    {
        const std::string& file = files_.at(request.index);
        std::size_t sent = 0;
        while (sent < request.length) {
            std::size_t size = (std::min)(piece_size, static_cast<std::size_t>(request.length) - sent);
            add_piece(request.index, request.offset + sent,
                      file.substr(static_cast<std::size_t>(request.offset) + sent, size));
            sent += size;
        }
        ClipboardFileChunkInfo end;
        end.hash = kHash;
        end.index = request.index;
        end.offset = request.offset + request.length;
        end.part = true;
        end.complete = true;
        reader_->add(end);
    }

    void add_piece(std::uint32_t index, std::uint64_t offset, const std::string& data)
    {
        ClipboardFileChunkInfo piece;
        piece.hash = kHash;
        piece.index = index;
        piece.offset = offset;
        piece.part = true;
        piece.data = data;
        reader_->add(piece);
    }

    void refuse(const ClipboardFileRequestInfo& request, bool lost = false)
    {
        ClipboardFileChunkInfo refusal;
        refusal.hash = kHash;
        refusal.index = request.index;
        refusal.offset = request.offset;
        refusal.part = true;
        refusal.unavailable = true;
        refusal.lost = lost;
        reader_->add(refusal);
    }

    struct Read {
        Result result = Result::Ok;
        std::string data;
    };

    Read read(std::uint32_t index, std::uint64_t offset, std::size_t size)
    {
        Read read;
        read.data.resize(size);
        std::size_t count = 0;
        read.result = reader_->read(index, offset, &read.data[0], size, count);
        read.data.resize(count);
        return read;
    }

    std::future<Read> start_read(std::uint32_t index, std::uint64_t offset, std::size_t size)
    {
        return std::async(std::launch::async, [this, index, offset, size]() {
            return read(index, offset, size);
        });
    }

    // answers everything that is asked for until the read is over
    Read finish(std::future<Read>& reading)
    {
        return finish(reading, [this](const ClipboardFileRequestInfo& request) {
            answer(request);
        });
    }

    Read finish(std::future<Read>& reading,
                const std::function<void(const ClipboardFileRequestInfo&)>& respond)
    {
        while (reading.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready) {
            for (const auto& request : take_requests()) {
                respond(request);
            }
        }
        return reading.get();
    }

    void wait_for_requests(int count)
    {
        for (int i = 0; i < 2000 && request_count_ < count; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_GE(request_count_, count);
    }

    std::vector<std::string> files_;
    std::unique_ptr<ClipboardFileReader> reader_;
    std::mutex mutex_;
    std::vector<ClipboardFileRequestInfo> requests_;
    std::atomic<int> request_count_{0};
};

TEST_F(ClipboardFileReaderTests, reads_a_file_and_asks_for_the_next_parts_ahead)
{
    create({contents(1050, 1)});
    auto reading = start_read(0, 0, 50);
    wait_for_requests(3);
    auto requests = take_requests();
    ASSERT_EQ(requests.size(), 3u);
    for (std::size_t i = 0; i < 3; ++i) {
        EXPECT_EQ(requests[i].hash, kHash);
        EXPECT_EQ(requests[i].index, 0u);
        EXPECT_EQ(requests[i].offset, i * 100);
        EXPECT_EQ(requests[i].length, 100u);
    }
    answer(requests[0]);
    auto result = reading.get();
    EXPECT_EQ(result.result, Result::Ok);
    EXPECT_EQ(result.data, files_[0].substr(0, 50));

    // the rest of the part is here
    EXPECT_EQ(read(0, 50, 50).data, files_[0].substr(50, 50));
    EXPECT_TRUE(take_requests().empty());

    // the next parts are on their way, and reading them asks for the one after them
    answer(requests[1]);
    EXPECT_EQ(read(0, 100, 100).data, files_[0].substr(100, 100));
    requests = take_requests();
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_EQ(requests[0].offset, 300u);

    // the last part is shorter
    reading = start_read(0, 1000, 500);
    result = finish(reading);
    EXPECT_EQ(result.result, Result::Ok);
    EXPECT_EQ(result.data, files_[0].substr(1000));
    EXPECT_EQ(read(0, 1050, 10).data, "");
    EXPECT_EQ(read(0, 1050, 10).result, Result::Ok);
}

TEST_F(ClipboardFileReaderTests, a_whole_file_arrives_unchanged)
{
    create({contents(2345, 1), "", contents(777, 2)});
    for (std::uint32_t index = 0; index < files_.size(); ++index) {
        // like Explorer, in blocks that don't match the parts
        std::string received;
        while (true) {
            auto reading = start_read(index, received.size(), 130);
            auto result = finish(reading);
            ASSERT_EQ(result.result, Result::Ok);
            if (result.data.empty()) {
                break;
            }
            received += result.data;
        }
        EXPECT_EQ(received, files_[index]);
    }
}

TEST_F(ClipboardFileReaderTests, asks_for_the_next_files_ahead)
{
    // a folder is listed with the size 0, like an empty file
    create({contents(20, 1), "", contents(150, 2), contents(30, 3), contents(400, 4)});
    auto reading = start_read(0, 0, 20);
    wait_for_requests(5);
    auto requests = take_requests();
    ASSERT_EQ(requests.size(), 5u);
    EXPECT_EQ(requests[0].index, 0u);
    EXPECT_EQ(requests[0].length, 20u);
    EXPECT_EQ(requests[1].index, 2u);
    EXPECT_EQ(requests[2].index, 2u);
    EXPECT_EQ(requests[2].offset, 100u);
    EXPECT_EQ(requests[2].length, 50u);
    EXPECT_EQ(requests[3].index, 3u);
    EXPECT_EQ(requests[4].index, 4u);
    for (const auto& request : requests) {
        answer(request);
    }
    EXPECT_EQ(reading.get().data, files_[0]);
    EXPECT_EQ(read(2, 0, 150).data, files_[2]);
    EXPECT_EQ(read(3, 0, 30).data, files_[3]);
}

TEST_F(ClipboardFileReaderTests, pieces_may_be_joined_or_sent_twice)
{
    create({contents(300, 1)});
    auto reading = start_read(0, 0, 300);
    wait_for_requests(3);
    // one piece that spans two parts, one that has arrived already, and one with a gap before it
    add_piece(0, 0, files_[0].substr(0, 150));
    add_piece(0, 20, files_[0].substr(20, 50));
    add_piece(0, 250, files_[0].substr(250, 50));
    add_piece(0, 140, files_[0].substr(140, 60));
    EXPECT_NE(reading.wait_for(std::chrono::milliseconds(50)), std::future_status::ready);
    add_piece(0, 200, files_[0].substr(200, 100));
    auto result = reading.get();
    EXPECT_EQ(result.result, Result::Ok);
    EXPECT_EQ(result.data, files_[0]);
}

TEST_F(ClipboardFileReaderTests, a_read_that_waits_is_told_that_the_file_is_not_available)
{
    create({contents(500, 1), contents(100, 2)});
    auto reading = start_read(0, 0, 200);
    auto result = finish(reading, [this](const ClipboardFileRequestInfo& request) {
        if (request.offset == 100) {
            refuse(request);
        }
        else {
            answer(request);
        }
    });
    EXPECT_EQ(result.result, Result::Unavailable);
    EXPECT_EQ(result.data, files_[0].substr(0, 100));

    // it is asked for again when it is read again
    reading = start_read(0, 100, 100);
    result = finish(reading);
    EXPECT_EQ(result.result, Result::Ok);
    EXPECT_EQ(result.data, files_[0].substr(100, 100));

    // an entry that does not exist
    EXPECT_EQ(read(2, 0, 10).result, Result::Unavailable);
}

TEST_F(ClipboardFileReaderTests, a_part_refused_ahead_of_time_is_not_asked_for_again_and_again)
{
    create({contents(1000, 1)});
    auto reading = start_read(0, 0, 10);
    wait_for_requests(3);
    auto requests = take_requests();
    refuse(requests[2]);
    answer(requests[0]);
    EXPECT_EQ(reading.get().result, Result::Ok);
    for (int i = 1; i < 9; ++i) {
        EXPECT_EQ(read(0, static_cast<std::uint64_t>(i) * 10, 10).result, Result::Ok);
    }
    EXPECT_TRUE(take_requests().empty());
}

TEST_F(ClipboardFileReaderTests, reads_fail_at_once_while_there_is_no_connection)
{
    create({contents(500, 1)});
    auto reading = start_read(0, 0, 200);
    wait_for_requests(3);
    answer(take_requests()[0]);
    auto start = std::chrono::steady_clock::now();
    reader_->set_connected(false);
    auto result = reading.get();
    EXPECT_EQ(result.result, Result::Lost);
    EXPECT_EQ(result.data, files_[0].substr(0, 100));
    take_requests();

    // what is here can still be read
    EXPECT_EQ(read(0, 0, 100).data, files_[0].substr(0, 100));
    EXPECT_EQ(read(0, 100, 100).result, Result::Lost);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));
    EXPECT_TRUE(take_requests().empty());

    // and the rest once the connection is back
    reader_->set_connected(true);
    reading = start_read(0, 100, 400);
    result = finish(reading);
    EXPECT_EQ(result.result, Result::Ok);
    EXPECT_EQ(result.data, files_[0].substr(100));
}

TEST_F(ClipboardFileReaderTests, the_owner_of_the_files_may_be_gone_for_a_while)
{
    create({contents(100, 1)});
    auto reading = start_read(0, 0, 100);
    wait_for_requests(1);
    refuse(take_requests()[0], true);
    EXPECT_EQ(reading.get().result, Result::Lost);
    reading = start_read(0, 0, 100);
    EXPECT_EQ(finish(reading).data, files_[0]);
}

TEST_F(ClipboardFileReaderTests, gives_up_when_nothing_arrives_anymore)
{
    auto limits = small_limits();
    limits.patience = std::chrono::milliseconds(800);
    create({contents(500, 1)}, limits);
    auto start = std::chrono::steady_clock::now();
    auto reading = start_read(0, 0, 100);
    wait_for_requests(3);

    // it waits as long as something keeps arriving
    for (std::size_t i = 0; i < 8; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        add_piece(0, i * 10, files_[0].substr(i * 10, 10));
    }
    auto result = reading.get();
    auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_EQ(result.result, Result::TimedOut);
    EXPECT_EQ(result.data, files_[0].substr(0, 80));
    EXPECT_GE(elapsed, std::chrono::milliseconds(1900));
    EXPECT_LT(elapsed, std::chrono::seconds(8));

    // the next try asks again
    take_requests();
    reading = start_read(0, 80, 20);
    EXPECT_EQ(finish(reading).data, files_[0].substr(80, 20));
}

TEST_F(ClipboardFileReaderTests, small_files_are_fetched_before_they_are_read)
{
    create({contents(250, 1), "", contents(120, 2), contents(500, 3)});
    EXPECT_FALSE(reader_->has_all());
    ASSERT_TRUE(reader_->fetch_all());
    // not more than a few at a time
    EXPECT_EQ(request_count_, 8);
    for (int i = 0; i < 100 && !reader_->has_all(); ++i) {
        for (const auto& request : take_requests()) {
            answer(request);
        }
    }
    EXPECT_TRUE(reader_->has_all());
    EXPECT_EQ(request_count_, 10);

    // they can be read without the other screen, and more than once
    reader_->set_connected(false);
    for (int i = 0; i < 2; ++i) {
        reader_->begin_use();
        EXPECT_EQ(read(0, 0, 250).data, files_[0]);
        EXPECT_EQ(read(2, 0, 120).data, files_[2]);
        EXPECT_EQ(read(3, 0, 500).data, files_[3]);
        reader_->end_use();
    }
    EXPECT_TRUE(reader_->has_all());
}

TEST_F(ClipboardFileReaderTests, files_that_don_t_fit_into_memory_are_not_fetched_ahead)
{
    create({contents(600, 1), contents(401, 2)});
    EXPECT_FALSE(reader_->fetch_all());
    EXPECT_TRUE(take_requests().empty());

    create({contents(600, 1), contents(400, 2)});
    EXPECT_TRUE(reader_->fetch_all());
    EXPECT_FALSE(take_requests().empty());

    // only folders and empty files: there is nothing to wait for
    create({"", ""});
    EXPECT_TRUE(reader_->fetch_all());
    EXPECT_TRUE(reader_->has_all());
    EXPECT_TRUE(take_requests().empty());
}

TEST_F(ClipboardFileReaderTests, fetching_ahead_goes_on_when_the_connection_is_back)
{
    create({contents(450, 1)});
    ASSERT_TRUE(reader_->fetch_all());
    auto requests = take_requests();
    ASSERT_EQ(requests.size(), 5u);
    answer(requests[0]);
    reader_->set_connected(false);
    // too late, or from before
    answer(requests[1]);
    EXPECT_FALSE(reader_->has_all());
    reader_->set_connected(true);
    requests = take_requests();
    ASSERT_EQ(requests.size(), 4u);
    EXPECT_EQ(requests[0].offset, 100u);
    for (const auto& request : requests) {
        answer(request);
    }
    EXPECT_TRUE(reader_->has_all());
    EXPECT_EQ(read(0, 0, 450).data, files_[0]);
}

TEST_F(ClipboardFileReaderTests, memory_is_limited_and_given_back)
{
    create({contents(5000, 1)});
    reader_->begin_use();
    std::string received;
    while (received.size() < 5000) {
        auto reading = start_read(0, received.size(), 250);
        received += finish(reading).data;
    }
    EXPECT_EQ(received, files_[0]);
    EXPECT_EQ(request_count_, 50);

    // the first parts have been forgotten and have to be requested again, the last ones not
    take_requests();
    EXPECT_EQ(read(0, 4900, 100).data, files_[0].substr(4900));
    EXPECT_TRUE(take_requests().empty());
    auto reading = start_read(0, 0, 100);
    EXPECT_EQ(finish(reading).data, files_[0].substr(0, 100));
    EXPECT_GT(request_count_, 50);

    // nothing is kept after the last paste
    take_requests();
    reader_->end_use();
    int before = request_count_;
    reading = start_read(0, 4900, 100);
    EXPECT_EQ(finish(reading).data, files_[0].substr(4900));
    EXPECT_GT(request_count_, before);
}

TEST_F(ClipboardFileReaderTests, two_pastes_at_once_both_get_everything)
{
    create({contents(4000, 1), contents(3000, 2)});
    std::atomic<bool> stop{false};
    std::thread other_screen([&]() {
        while (!stop) {
            for (const auto& request : take_requests()) {
                answer(request, 70);
            }
            std::this_thread::yield();
        }
    });
    auto paste = [this](std::size_t block) {
        std::string received;
        for (std::uint32_t index = 0; index < 2; ++index) {
            std::size_t offset = 0;
            while (true) {
                auto result = read(index, offset, block);
                if (result.result != Result::Ok || result.data.empty()) {
                    break;
                }
                offset += result.data.size();
                received += result.data;
            }
        }
        return received;
    };
    auto first = std::async(std::launch::async, paste, 256);
    auto second = std::async(std::launch::async, paste, 77);
    EXPECT_EQ(first.get(), files_[0] + files_[1]);
    EXPECT_EQ(second.get(), files_[0] + files_[1]);
    stop = true;
    other_screen.join();
}

TEST_F(ClipboardFileReaderTests, many_small_files_are_fetched_quickly)
{
    std::vector<std::string> files;
    for (int i = 0; i < 10000; ++i) {
        files.push_back(contents(static_cast<std::size_t>(i % 50), i));
    }
    ClipboardFileReaderLimits limits;
    create(files, limits);
    auto start = std::chrono::steady_clock::now();
    ASSERT_TRUE(reader_->fetch_all());
    EXPECT_EQ(request_count_, 64);
    for (auto requests = take_requests(); !requests.empty(); requests = take_requests()) {
        for (const auto& request : requests) {
            answer(request, 32768);
        }
    }
    EXPECT_TRUE(reader_->has_all());
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));
}

} // namespace inputleap
