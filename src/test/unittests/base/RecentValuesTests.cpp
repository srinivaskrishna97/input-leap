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

#include "base/RecentValues.h"

#include <gtest/gtest.h>

#include <string>

namespace inputleap {

TEST(RecentValuesTests, forgets_the_oldest_value)
{
    RecentValues<int, std::string> values(2);
    EXPECT_EQ(values.find(1), nullptr);
    values.put(1, "a");
    values.put(2, "b");
    values.put(3, "c");
    EXPECT_EQ(values.find(1), nullptr);
    ASSERT_NE(values.find(2), nullptr);
    EXPECT_EQ(*values.find(2), "b");
    ASSERT_NE(values.find(3), nullptr);
    EXPECT_EQ(*values.find(3), "c");
}

TEST(RecentValuesTests, a_value_that_is_used_again_and_again_is_not_forgotten)
{
    // copying the same files a few times in a row used to make them unavailable
    RecentValues<int, std::string> values(4);
    for (int i = 0; i < 10; ++i) {
        values.put(1, std::to_string(i));
        ASSERT_NE(values.find(1), nullptr);
        EXPECT_EQ(*values.find(1), std::to_string(i));
    }
    values.put(2, "b");
    values.put(3, "c");
    values.put(4, "d");
    values.put(1, "again");
    values.put(5, "e");
    EXPECT_EQ(values.find(2), nullptr);
    ASSERT_NE(values.find(1), nullptr);
    EXPECT_EQ(*values.find(1), "again");
}

TEST(RecentValuesTests, erased_values_are_gone)
{
    RecentValues<int, std::string> values(4);
    values.put(1, "a");
    values.put(2, "b");
    values.erase(1);
    values.erase(7);
    EXPECT_EQ(values.find(1), nullptr);
    EXPECT_NE(values.find(2), nullptr);
}

} // namespace inputleap
