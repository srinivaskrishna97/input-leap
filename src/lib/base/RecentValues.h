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

#include <algorithm>
#include <cstddef>
#include <deque>
#include <utility>

namespace inputleap {

/// Remembers a value for each of the few keys that were used most recently.
template<class Key, class Value>
class RecentValues {
public:
    explicit RecentValues(std::size_t limit) : limit_{limit} { }

    /// Remembers \p value for \p key, which becomes the most recent one. The oldest key is
    /// forgotten if there are too many.
    void put(const Key& key, Value value)
    {
        erase(key);
        values_.emplace_back(key, std::move(value));
        if (values_.size() > limit_) {
            values_.pop_front();
        }
    }

    /// Returns nullptr if there is no value for \p key.
    const Value* find(const Key& key) const
    {
        for (const auto& entry : values_) {
            if (entry.first == key) {
                return &entry.second;
            }
        }
        return nullptr;
    }

    void erase(const Key& key)
    {
        values_.erase(std::remove_if(values_.begin(), values_.end(),
                                     [&key](const std::pair<Key, Value>& entry) {
                                         return entry.first == key;
                                     }),
                      values_.end());
    }

private:
    std::size_t limit_;
    std::deque<std::pair<Key, Value>> values_;  // the oldest first
};

} // namespace inputleap
