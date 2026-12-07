#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>

#include <drogon/drogon.h>

int main(int argc, char** argv) {
    using namespace drogon;
    const auto port = static_cast<std::uint16_t>(argc > 1 ? std::atoi(argv[1]) : 8082);
    const auto threads = static_cast<std::size_t>(argc > 2 ? std::atoi(argv[2]) : 1);

    app().registerHandler("/plaintext", [](const HttpRequestPtr&, std::function<void(const HttpResponsePtr&)>&& respond) {
        const auto response = HttpResponse::newHttpResponse();
        response->setContentTypeCode(CT_TEXT_PLAIN);
        response->setBody("Hello, World!");
        respond(response);
    }, {Get});

    app().registerHandler("/json", [](const HttpRequestPtr&, std::function<void(const HttpResponsePtr&)>&& respond) {
        const auto response = HttpResponse::newHttpResponse();
        response->setContentTypeCode(CT_APPLICATION_JSON);
        response->setBody(R"({"message":"Hello, World!"})");
        respond(response);
    }, {Get});

    std::printf("drogon listening on http://0.0.0.0:%u with %zu thread(s) (/plaintext, /json)\n", port, threads);
    std::fflush(stdout);

    // One listener per I/O thread, as owl and the raw h2o bench have: by
    // default drogon accepts on one thread and hands connections out.
    app().enableReusePort();
    app().setLogLevel(trantor::Logger::kWarn)
         .addListener("0.0.0.0", port)
         .setThreadNum(threads)
         .run();
}
