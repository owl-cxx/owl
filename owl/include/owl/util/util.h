#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <ranges>
#include <string_view>
#include <utility>

#include <h2o.h>

#include "view_map.h"

namespace owl::util {
    // ASCII case-insensitive character equality
    [[nodiscard]] inline bool
    eq_char_ci(const char x, const char y) noexcept {
        const auto ux = static_cast<unsigned char>(x);
        const auto uy = static_cast<unsigned char>(y);
        return ux == uy || std::tolower(ux) == std::tolower(uy);
    }

    // ASCII case-insensitive string equality
    [[nodiscard]] inline bool
    eq_ci(std::string_view a, std::string_view b) noexcept {
        return std::ranges::equal(a, b, eq_char_ci);
    }

    // The pair that makes a hashed container key on a field name the way
    // the wire does. FNV-1a over the lowered bytes: names are short, and
    // equal-ignoring-case must hash equal. Transparent, so a string_view
    // looks up without building a string.
    struct hash_ci final {
        using is_transparent = void;

        [[nodiscard]] std::size_t operator()(const std::string_view text) const noexcept {
            std::size_t h = 14695981039346656037ull;
            for (const char c : text) {
                h ^= static_cast<std::size_t>(std::tolower(static_cast<unsigned char>(c)));
                h *= 1099511628211ull;
            }
            return h;
        }
    };

    struct equal_ci final {
        using is_transparent = void;

        [[nodiscard]] bool operator()(const std::string_view a, const std::string_view b) const noexcept {
            return eq_ci(a, b);
        }
    };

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
