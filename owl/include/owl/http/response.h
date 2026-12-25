#pragma once

// Status and body are fixed at construction so a Response is the value
// middleware threads through next() -- headers are the only thing added
// on the way out. Factories name the usual shapes; a free constructor
// would leave Content-Type unset.
//
// A header is one entry whatever case it is named in: the factories store
// h2o's lower-case token names, a handler writes "Content-Type", and two
// entries would go out as two fields. They are kept in a flat list in the
// order they were first set: a response carries a handful, a Response is
// moved several times on its way out, and a hashed map paid for every one
// of those moves by hashing a name again. Every name and value is checked on
// the way in, and one that could break its line throws
// std::invalid_argument -- which a handler leaves to become the 500
// floor, the right answer to a redirect built from hostile input.

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <h2o.h>
#include <nlohmann/json.hpp>

#include <coro/async_generator.h>
#include <coro/task.h>
#include <coro/algo/fmap.h>

#include "cookie.h"
#include "detail/finish.h"
#include "policy.h"
#include "upgrade.h"
#include "owl/util/util.h"

namespace owl {
    using StreamBody = coro::async_generator<std::string>;
    using Body = std::variant<std::monostate, std::string, StreamBody, detail::WsUpgradePtr>;

    namespace detail {
        // A string literal, which the consteval constructor is there to
        // insist on: a field can then point at it instead of owning a
        // copy, and h2o is handed the same bytes, not a copy in the pool.
        struct FieldLiteral final {
            std::string_view text;

            template <std::size_t N>
            consteval FieldLiteral(const char (&literal)[N]) : text(literal, N - 1) {
                if (!util::is_field_value(text)) throw std::invalid_argument("not a field value");
            }
        };
    }

    class Response final {
    public:
        [[nodiscard]] static Response ok(const std::string_view text, const int status = 200) {
            Response response{status, std::string{text}};
            response.set_fixed_header(H2O_TOKEN_CONTENT_TYPE, "text/plain; charset=utf-8");
            return response;
        }

        // string_view wins over nlohmann::json for const char*, so
        // json("{\"a\":1}") is raw JSON, not a dumped JSON string.
        [[nodiscard]] static Response json(const std::string_view body, const int status = 200) {
            Response response{status, std::string{body}};
            response.set_fixed_header(H2O_TOKEN_CONTENT_TYPE, "application/json");
            return response;
        }

        template <typename T> requires (!std::convertible_to<T, std::string_view>)
        [[nodiscard]] static Response json(const T& value, const int status = 200) {
            return json(std::string_view{nlohmann::json(value).dump()}, status);
        }

        [[nodiscard]] static Response body(
            const std::string_view body,
            const std::string_view content_type,
            const int status = 200
        ) {
            Response response{status, std::string{body}};
            response.set_token_header(H2O_TOKEN_CONTENT_TYPE, content_type);
            return response;
        }

        [[nodiscard]] static Response error(const int status) {
            return ok(policy::canned_reason(status), status);
        }

        [[nodiscard]] static Response no_content() {
            return Response{204, std::monostate{}};
        }

        [[nodiscard]] static Response redirect(const std::string_view location, const int status = 302) {
            Response response{status, std::string{}};
            response.set_token_header(H2O_TOKEN_LOCATION, location);
            return response;
        }

        [[nodiscard]] static Response stream(
            StreamBody body,
            const std::string_view content_type,
            const int status = 200
        ) {
            Response response{status, std::move(body)};
            response.set_token_header(H2O_TOKEN_CONTENT_TYPE, content_type);
            return response;
        }

        [[nodiscard]] static Response sse(StreamBody body, const int status = 200) {
            Response response{status, std::move(body) | coro::fmap(detail::frame_sse)};
            response.add_header("cache-control", "no-cache");
            response.set_fixed_header(H2O_TOKEN_CONTENT_TYPE, "text/event-stream");
            return response;
        }

        [[nodiscard]] int status() const noexcept {
            return status_;
        }

        [[nodiscard]] bool is_upgrade() const noexcept {
            return std::holds_alternative<detail::WsUpgradePtr>(body_);
        }

        // Status 101 is for middleware to read; nothing sends it. The driver
        // stages the headers and the engine writes the handshake.
        [[nodiscard]] static Response websocket(detail::WsUpgradePtr upgrade) {
            return Response{101, std::move(upgrade)};
        }

        // The driver's half of an upgrade. Headers and cookies middleware added
        // go into req->res, where h2o_http1_upgrade flattens them into the 101;
        // dropping them would silently lose a session cookie set on the way out.
        [[nodiscard]] detail::WsUpgradePtr stage_upgrade(this Response self, h2o_req_t* req) {
            self.flush_headers(req);
            return std::get<detail::WsUpgradePtr>(std::move(self.body_));
        }

        template <typename Self>
        auto&& header(this Self&& self, const std::string_view name, const std::string_view value) {
            self.add_header(name, value);
            return std::forward<Self>(self);
        }

        // What a layer on the way out sees of a header set further in, so
        // it can merge (Vary) rather than clobber. Any case finds it.
        [[nodiscard]] std::optional<std::string_view> header(const std::string_view name) const noexcept {
            const auto* const field = find(name);
            if (field == nullptr) return std::nullopt;
            return field->text();
        }

        template <typename Self>
        auto&& set_cookie(this Self&& self, const cookie& c) {
            self.add_token_header(H2O_TOKEN_SET_COOKIE, format_cookie(c));
            return std::forward<Self>(self);
        }

        [[nodiscard]] bool is_stream() const noexcept {
            return std::holds_alternative<StreamBody>(body_);
        }

        // Everything but a stream is whole already and goes out within
        // this call -- h2o copies the body -- so it needs neither a
        // coroutine frame nor the Response moved into one. An upgrade that
        // reaches here was never staged, which is a 500.
        void send_whole(h2o_req_t* const req) const {
            if (is_upgrade()) {
                Response::error(500).send_whole(req);
                return;
            }

            detail::write_status(req, status_);
            flush_headers(req);

            if (const auto* text = std::get_if<std::string>(&body_); text != nullptr && has_body_) {
                req->res.content_length = text->size();
                h2o_send_inline(req, text->data(), text->size());
                return;
            }

            h2o_send_inline(req, "", 0);
        }

        coro::task<> send(this Response self, h2o_req_t* req) {
            auto* const stream = std::get_if<StreamBody>(&self.body_);
            if (stream == nullptr) {
                self.send_whole(req);
                co_return;
            }

            detail::write_status(req, self.status_);
            self.flush_headers(req);
            co_await detail::write_stream(req, std::move(*stream));
        }

    private:
        explicit Response(const int status, Body body) noexcept
            : body_(std::move(body)),
              status_(status),
              has_body_(std::holds_alternative<std::string>(body)) {
        }

        static void require_value(const std::string_view value) {
            if (!util::is_field_value(value)) throw std::invalid_argument("response header value contains CR, LF or NUL");
        }

        void add_token_header(const h2o_token_t* const token, const std::string_view value) {
            require_value(value);
            if (token == H2O_TOKEN_SET_COOKIE) {
                cookies_.emplace_back(value);
                return;
            }
            set({token->buf.base, token->buf.len}, token).value = value;
        }

        void set_token_header(const h2o_token_t* const token, const std::string_view value) {
            require_value(value);
            set({token->buf.base, token->buf.len}, token).value = value;
        }

        void set_fixed_header(const h2o_token_t* const token, const detail::FieldLiteral value) {
            set({token->buf.base, token->buf.len}, token).fixed = value.text;
        }

        // The first spelling of a name is the one kept, and so the one
        // HTTP/1 sends; a later set under another case replaces the value.
        void add_header(const std::string_view name, const std::string_view value) {
            if (!util::is_field_name(name)) throw std::invalid_argument("response header name is not a token");
            require_value(value);
            set(name, nullptr).value = value;
        }

        // A field set by token keeps the token and no name of its own, so
        // flushing it needs no lookup and no copy of the name. `fixed`,
        // when set, is the value and has static storage.
        struct Field final {
            std::string name;
            std::string value;
            std::string_view fixed;
            const h2o_token_t* token;

            [[nodiscard]] std::string_view label() const noexcept {
                return token != nullptr ? std::string_view{token->buf.base, token->buf.len} : std::string_view{name};
            }

            [[nodiscard]] std::string_view text() const noexcept {
                return fixed.data() != nullptr ? fixed : std::string_view{value};
            }
        };

        [[nodiscard]] const Field* find(const std::string_view name) const noexcept {
            const auto it = std::ranges::find_if(headers_, [name](const Field& field) {
                return util::eq_ci(field.label(), name);
            });
            return it == headers_.end() ? nullptr : std::to_address(it);
        }

        // The field of that name with its value cleared, for the caller
        // to fill in: the one already there, or a new one at the end.
        [[nodiscard]] Field& set(const std::string_view name, const h2o_token_t* const token) {
            if (const auto* const found = find(name)) {
                Field& field = headers_[static_cast<std::size_t>(found - headers_.data())];
                field.fixed = {};
                return field;
            }
            return headers_.emplace_back(token != nullptr ? std::string{} : std::string{name}, std::string{}, std::string_view{}, token);
        }

        void flush_headers(h2o_req_t* req) const {
            for (const Field& field : headers_) {
                const std::string_view name = field.label();
                const std::string_view value = field.text();
                if (field.token != nullptr) {
                    const bool fixed = field.fixed.data() != nullptr;
                    const auto bytes = fixed ? h2o_iovec_init(value.data(), value.size()) : detail::dup(&req->pool, value);
                    h2o_add_header(&req->pool, &req->res.headers, field.token, nullptr, bytes.base, bytes.len);
                    continue;
                }
                const auto lowered = detail::dup(&req->pool, name);
                h2o_strtolower(lowered.base, lowered.len);
                const auto original = detail::dup(&req->pool, name);
                const auto copy = detail::dup(&req->pool, value);
                h2o_add_header_by_str(
                    &req->pool, &req->res.headers,
                    lowered.base, lowered.len,
                    1, original.base,
                    copy.base, copy.len
                );
            }
            for (const auto& cookie : cookies_) {
                const auto copy = detail::dup(&req->pool, cookie);
                h2o_add_header(&req->pool, &req->res.headers, H2O_TOKEN_SET_COOKIE, nullptr, copy.base, copy.len);
            }
        }

        Body body_{};
        const int status_{200};
        const bool has_body_{false};

        std::vector<std::string> cookies_{};
        std::vector<Field> headers_{};
    };
}
