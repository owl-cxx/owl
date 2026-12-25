#pragma once

#include <algorithm>
#include <cstddef>
#include <ranges>
#include <string_view>
#include <utility>

#include <h2o.h>

#include "view_map.h"

namespace owl::util {
    // ASCII only, and inline: std::tolower is a call into libc that reads
    // the locale, for every byte of every name compared.
    [[nodiscard]] constexpr char lower_ascii(const char c) noexcept {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
    }

    // ASCII case-insensitive character equality
    [[nodiscard]] constexpr bool
    eq_char_ci(const char x, const char y) noexcept {
        return x == y || lower_ascii(x) == lower_ascii(y);
    }

    // ASCII case-insensitive string equality
    [[nodiscard]] constexpr bool
    eq_ci(const std::string_view a, const std::string_view b) noexcept {
        return std::ranges::equal(a, b, eq_char_ci);
    }

    // A field value that would end its own line carries whatever follows
    // as a header of the attacker's choosing -- a redirect to a location
    // read from the query is all it takes. NUL is refused with CR and LF
    // because a C-string reader downstream would stop there.
    [[nodiscard]] constexpr bool is_field_value(const std::string_view value) noexcept {
        return value.find_first_of(std::string_view{"\r\n\0", 3}) == std::string_view::npos;
    }

    // A field name is a token (RFC 9110 5.6.2); the separators that could
    // break the line or the name are what matter here.
    [[nodiscard]] constexpr bool is_field_name(const std::string_view name) noexcept {
        if (name.empty()) return false;
        return std::ranges::none_of(name, [](const char c) {
            return static_cast<unsigned char>(c) <= ' ' || c == ':' || c == 0x7f;
        });
    }

    [[nodiscard]] constexpr bool is_word_char(const char c) noexcept {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    }

    [[nodiscard]] inline bool is_json_content_type(std::string_view ct) noexcept {
        while (!ct.empty() && (ct.front() == ' ' || ct.front() == '\t')) ct.remove_prefix(1);
        constexpr std::string_view json = "application/json";
        if (ct.size() < json.size() || !eq_ci(ct.substr(0, json.size()), json)) return false;
        if (ct.size() == json.size()) return true;
        const char next = ct[json.size()];
        return next == ';' || next == ' ' || next == '\t';
    }

    inline auto parse_query_req(h2o_req_t* const req) -> view_map {
        if (req->path.base != nullptr && req->query_at != SIZE_MAX && req->query_at < req->path.len) {
            return std::string_view(req->path.base, req->path.len).substr(req->query_at + 1)
                | std::views::split('&')
                | std::views::transform([](auto&& rng) {
                    return std::string_view{rng};
                })
                | std::views::filter([](const std::string_view view) {
                    return !view.empty();
                })
                | std::views::transform([](std::string_view view) {
                    const auto eq_pos = view.find('=');
                    return eq_pos == std::string_view::npos
                               ? std::pair<std::string_view, std::string_view>{view, {}}
                               : std::pair{view.substr(0, eq_pos), view.substr(eq_pos + 1)};
                })
                | std::ranges::to<view_map>();
        }

        return view_map{};
    }
}
