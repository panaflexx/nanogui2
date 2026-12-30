/*
 * dict.hpp — move-only C++ owner for a DictValue tree (include/dict.h).
 *
 * A Dict either owns its node (parse, object, array, string, set, push) or
 * is a non-owning view (get, at, array iteration). Views must not outlive
 * the tree they point into. Copying is disabled; move transfers ownership.
 */
#pragma once

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "dict.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <string>

class Dict {
public:
    Dict() noexcept = default;
    ~Dict() { reset(); }

    Dict(Dict &&other) noexcept
        : m_v(other.m_v), m_owned(other.m_owned) {
        other.m_v = nullptr;
        other.m_owned = false;
    }
    Dict &operator=(Dict &&other) noexcept {
        if (this != &other) {
            reset();
            m_v = other.m_v;
            m_owned = other.m_owned;
            other.m_v = nullptr;
            other.m_owned = false;
        }
        return *this;
    }

    Dict(const Dict &) = delete;
    Dict &operator=(const Dict &) = delete;

    explicit operator bool() const { return m_v != nullptr; }

    static Dict parse(const std::string &text) {
        if (text.empty())
            throw std::runtime_error("invalid JSON");
        char err[256] = {};
        DictValue *value = dict_deserialize_json(text.data(), text.size(), text.size(),
                                                  err, sizeof err);
        if (!value)
            throw std::runtime_error(err[0] ? err : "invalid JSON");
        return Dict(value, true);
    }

    static Dict object() { return Dict(create(dict_create_object), true); }
    static Dict array()  { return Dict(create(dict_create_array), true); }

    static Dict string(const std::string &text) {
        DictValue *value = dict_create_string(text.c_str());
        if (!value)
            throw std::runtime_error("could not create JSON string");
        return Dict(value, true);
    }
    static Dict boolean(bool value) {
        return Dict(create([&]() { return dict_create_bool(value ? 1 : 0); }), true);
    }
    static Dict number(double value) {
        return Dict(create([&]() { return dict_create_number(value); }), true);
    }

    bool is_null() const   { return !m_v || m_v->type == DICT_NULL; }
    bool is_object() const { return m_v && m_v->type == DICT_OBJECT; }
    bool is_array() const  { return m_v && m_v->type == DICT_ARRAY; }
    bool is_string() const { return m_v && m_v->type == DICT_STRING; }
    bool is_bool() const   { return m_v && m_v->type == DICT_BOOL; }
    bool is_number() const {
        return m_v && (m_v->type == DICT_NUMBER || m_v->type == DICT_INT64);
    }

    bool contains(const char *key) const { return dict_object_get(m_v, key) != nullptr; }

    /* Non-owning. A missing key, or a lookup on a non-object, is an empty Dict. */
    Dict get(const char *key) const {
        return Dict(dict_object_get(m_v, key), false);
    }

    size_t size() const {
        if (!is_array())
            return 0;
        return m_v->array_value.length;
    }

    Dict at(size_t index) const {
        if (!is_array() || index >= m_v->array_value.length)
            throw std::runtime_error("JSON array index is out of range");
        return Dict(m_v->array_value.items[index], false);
    }

    std::string as_string() const {
        if (!is_string() || !m_v->string_value)
            throw std::runtime_error("JSON value is not a string");
        return m_v->string_value;
    }

    bool as_bool() const {
        if (!is_bool())
            throw std::runtime_error("JSON value is not a boolean");
        return m_v->bool_value != 0;
    }

    int as_int() const {
        if (!is_number())
            throw std::runtime_error("JSON value is not a number");
        const double n = m_v->type == DICT_INT64
            ? static_cast<double>(m_v->int64_value)
            : m_v->number_value;
        if (!(n >= -2147483648.0 && n <= 2147483647.0))
            throw std::runtime_error("JSON number is out of range");
        const int whole = static_cast<int>(n);
        if (static_cast<double>(whole) != n)
            throw std::runtime_error("JSON number is not an integer");
        return whole;
    }

    /* Object field, or "" when the key is missing or not a string. */
    std::string text(const char *key) const {
        Dict value = get(key);
        if (!value.is_string() || !value.m_v->string_value)
            return {};
        return value.m_v->string_value;
    }

    /* Object field. `fallback` is used only when the key is absent. */
    bool boolean(const char *key, bool fallback) const {
        Dict value = get(key);
        if (!value)
            return fallback;
        return value.as_bool();
    }

    std::string require_text(const char *key) const {
        Dict value = get(key);
        if (!value.is_string())
            throw std::runtime_error(std::string(key) + " is missing");
        return value.as_string();
    }

    void set(const char *key, Dict value) {
        if (!is_object())
            throw std::runtime_error("JSON set on a non-object");
        if (!value.m_owned || !value.m_v)
            throw std::runtime_error("JSON set requires an owned value");
        if (!dict_object_set(m_v, key, value.m_v))
            throw std::runtime_error("JSON set failed");
        value.m_v = nullptr;
        value.m_owned = false;
    }

    void push(Dict value) {
        if (!is_array())
            throw std::runtime_error("JSON push on a non-array");
        if (!value.m_owned || !value.m_v)
            throw std::runtime_error("JSON push requires an owned value");
        if (!dict_array_append(m_v, value.m_v))
            throw std::runtime_error("JSON push failed");
        value.m_v = nullptr;
        value.m_owned = false;
    }

    std::string dump() const {
        if (!m_v)
            throw std::runtime_error("cannot serialize a null JSON value");
        size_t capacity = 256;
        for (;;) {
            std::string buffer(capacity, '\0');
            if (dict_serialize_json(m_v, buffer.data(), buffer.size(), 0)) {
                buffer.resize(std::strlen(buffer.c_str()));
                return buffer;
            }
            if (capacity >= 16u * 1024u * 1024u)
                throw std::runtime_error("JSON value is too large to serialize");
            capacity *= 2;
        }
    }

    class iterator {
    public:
        iterator(const DictValue *array, size_t index) : m_array(array), m_index(index) {}
        Dict operator*() const {
            return Dict(m_array->array_value.items[m_index], false);
        }
        iterator &operator++() { ++m_index; return *this; }
        bool operator!=(const iterator &other) const { return m_index != other.m_index; }
    private:
        const DictValue *m_array;
        size_t m_index;
    };

    iterator begin() const {
        if (!m_v)
            return iterator(nullptr, 0);
        if (!is_array())
            throw std::runtime_error("JSON value is not an array");
        return iterator(m_v, 0);
    }
    iterator end() const {
        if (!is_array())
            return iterator(m_v, 0);
        return iterator(m_v, m_v->array_value.length);
    }

private:
    Dict(DictValue *value, bool owned) : m_v(value), m_owned(owned) {}

    template <typename Make>
    static DictValue *create(Make make) {
        DictValue *value = make();
        if (!value)
            throw std::runtime_error("out of memory");
        return value;
    }

    void reset() {
        if (m_owned)
            dict_destroy(m_v);
        m_v = nullptr;
        m_owned = false;
    }

    DictValue *m_v = nullptr;
    bool m_owned = false;
};
