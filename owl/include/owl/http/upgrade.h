#pragma once

// How a route asks to be upgraded. Expressed as a Response so middleware
// still sees HTTP, and so the driver -- which holds h2o_req_t -- is the
// only thing that may touch the request after 101.
//
// In http/ and not ws/ because it is one of the things a Response can
// carry: Response holds it, the WebSocket layer above fills it in, and the
// session it mentions is only ever a forward declaration here. That keeps
// http/ from including anything of ws/.

#include <memory>

#include <coro/task.h>

namespace owl::ws::detail {
    struct Session;
}

namespace owl::detail {
    struct WsUpgrade {
        WsUpgrade() = default;
        WsUpgrade(const WsUpgrade&) = delete;
        WsUpgrade& operator=(const WsUpgrade&) = delete;
        virtual ~WsUpgrade() = default;
        [[nodiscard]] virtual coro::task<void> make(ws::detail::Session* session) = 0;
    };

    using WsUpgradePtr = std::unique_ptr<WsUpgrade>;
}
