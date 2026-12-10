#ifndef CONCURRENT_UNORDERED_MAP_H
#define CONCURRENT_UNORDERED_MAP_H

#include <unordered_map>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

template<typename Key, typename Value, typename Hash = std::hash<Key>>
class ConcurrentUnorderedMap final {
public:
    ConcurrentUnorderedMap() = default;
    ConcurrentUnorderedMap(const ConcurrentUnorderedMap&) = delete;
    ConcurrentUnorderedMap& operator=(const ConcurrentUnorderedMap&) = delete;

    void InsertOrAssign(const Key& key, const Value& value) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_map.insert_or_assign(key, value);
    }

    void InsertOrAssign(Key&& key, const Value& value) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_map.insert_or_assign(std::move(key), value);
    }

    void InsertOrAssign(const Key& key, Value&& value) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_map.insert_or_assign(key, std::move(value));
    }

    void InsertOrAssign(Key&& key, Value&& value) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_map.insert_or_assign(std::move(key), std::move(value));
    }

    void Erase(const Key& key) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_map.erase(key);
    }

    void Erase(Key&& key) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_map.erase(key);
    }

    std::optional<Value> Get(const Key& key) {
        std::lock_guard<std::mutex> lock(m_mutex);

        const auto it = m_map.find(key);
        if (it != m_map.end()) {
            return it->second;
        }

        return std::nullopt;
    }

    std::optional<Value> Get(Key&& key) {
        std::lock_guard<std::mutex> lock(m_mutex);

        const auto it = m_map.find(key);
        if (it != m_map.end()) {
            return it->second;
        }

        return std::nullopt;
    }

    std::optional<Value> Pop(const Key& key) {
        std::lock_guard<std::mutex> lock(m_mutex);

        const auto it = m_map.find(key);
        if (it != m_map.end()) {
            std::optional<Value> value = std::move(it->second);
            m_map.erase(it);
            return value;
        }

        return std::nullopt;
    }

    std::vector<Value> PopAll() {
        std::lock_guard<std::mutex> lock(m_mutex);

        std::vector<Value> values;
        values.reserve(m_map.size());

        for (auto& entry : m_map) {
            values.push_back(std::move(entry.second));
        }

        m_map.clear();
        return values;
    }

    bool Assign(const Key& key, Value&& value) {
        std::lock_guard<std::mutex> lock(m_mutex);

        const auto it = m_map.find(key);
        if (it != m_map.end()) {
            it->second = std::move(value);
            return true;
        }

        return false;
    }

    size_t Size() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_map.size();
    }

    bool Contains(const Key& key) {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_map.contains(key);
    }

    bool Contains(Key&& key) {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_map.contains(key);
    }

private:
    std::unordered_map<Key, Value, Hash> m_map;
    std::mutex m_mutex;
};

#endif //CONCURRENT_UNORDERED_MAP_H
