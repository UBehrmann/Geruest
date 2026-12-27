/**
 * @file StaticCompression_tests.cpp
 * @brief Gzip for static text files served from disk, including the cached variants.
 */

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <zlib.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "Geruest.hpp"

using namespace geruest;

namespace {

bool setSocketTimeouts(int fd, int timeoutMs) {
    timeval tv{};
    tv.tv_sec  = timeoutMs / 1000;
    tv.tv_usec = static_cast<suseconds_t>((timeoutMs % 1000) * 1000);
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0;
}

void wakeAcceptOnLocalhost(int port) {
    if (port <= 0 || port > 65535) {
        return;
    }
    const int c = socket(AF_INET, SOCK_STREAM, 0);
    if (c < 0) {
        return;
    }
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port   = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    (void)::connect(c, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    close(c);
}

int connectTo(int port, int timeoutMs = 5000) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    if (!setSocketTimeouts(fd, timeoutMs)) {
        close(fd);
        return -1;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        close(fd);
        return -1;
    }

    const int connectRc = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (connectRc != 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (connectRc != 0) {
        pollfd pfd{fd, POLLOUT, 0};
        if (poll(&pfd, 1, timeoutMs) <= 0) {
            close(fd);
            return -1;
        }
        int sockErr = 0;
        socklen_t errLen = sizeof(sockErr);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &sockErr, &errLen) != 0 || sockErr != 0) {
            close(fd);
            return -1;
        }
    }

    if (fcntl(fd, F_SETFL, flags) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

bool sendAll(int fd, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    while (sent < len) {
        const ssize_t n = ::send(fd, p + sent, len - sent, 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

std::string httpGet(int port, const std::string& path, const std::string& extraHeaders = {}) {
    const int fd = connectTo(port);
    if (fd < 0) {
        return {};
    }
    const std::string request = "GET " + path + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n" +
                                extraHeaders + "\r\n";
    std::string response;
    if (sendAll(fd, request.data(), request.size())) {
        char    buf[8192];
        ssize_t n = 0;
        while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0) {
            response.append(buf, static_cast<size_t>(n));
        }
    }
    close(fd);
    return response;
}

std::string headerValue(const std::string& response, const std::string& name) {
    const std::string needle = "\r\n" + name + ": ";
    const size_t      start = response.find(needle);
    if (start == std::string::npos || start > response.find("\r\n\r\n")) {
        return {};
    }
    const size_t value = start + needle.size();
    return response.substr(value, response.find("\r\n", value) - value);
}

std::string body(const std::string& response) {
    const size_t split = response.find("\r\n\r\n");
    return split == std::string::npos ? std::string() : response.substr(split + 4);
}

std::string gunzip(const std::string& input) {
    z_stream stream{};
    if (inflateInit2(&stream, 15 + 16) != Z_OK) {
        return {};
    }
    stream.next_in  = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    stream.avail_in = static_cast<uInt>(input.size());
    std::string out;
    char        buf[8192];
    int         ret = Z_OK;
    while (ret == Z_OK) {
        stream.next_out  = reinterpret_cast<Bytef*>(buf);
        stream.avail_out = sizeof(buf);
        ret = inflate(&stream, Z_NO_FLUSH);
        out.append(buf, sizeof(buf) - stream.avail_out);
    }
    inflateEnd(&stream);
    return ret == Z_STREAM_END ? out : std::string();
}

constexpr const char* kGzip = "Accept-Encoding: gzip, deflate\r\n";

class StaticCompressionTest : public ::testing::Test {
   protected:
    void SetUp() override {
        root_ = std::filesystem::temp_directory_path() /
                ("geruest_gzip_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(root_ / "html");
        std::filesystem::create_directories(root_ / "assets/css");
        std::filesystem::create_directories(root_ / "components");
        std::ofstream(root_ / "html/index.html")
            << "<html><body><!-- page note -->{/components/header.html}" + std::string(4000, 'a') + "</body></html>";
        std::ofstream(root_ / "components/header.html") << "<header><!-- component note -->Title</header>";
        std::ofstream(root_ / "assets/css/big.css") << css_;
        std::ofstream(root_ / "assets/css/small.css") << "body{}";

        std::filesystem::create_directories(root_ / "html/members");
        std::ofstream(root_ / "html/members/list.html") << "<html><body>members only</body></html>";

        std::filesystem::create_directories(root_ / "assets/docs");
        std::ofstream(root_ / "assets/docs/report.txt") << "report";

        server_.addRoot(root_.string());
        server_.setBasicAuth(true);
        server_.addBasicAuthUser("user", "pw");
        server_.addProtectedPage("/report.txt");
        server_.addProtectedPage("/api/admin");
        server_.addRoute("/api/admin", [](const HTTPRequest&) { return HTTPResponse("200 OK"); });
        server_.addGatedPage("/members/*", [](const HTTPRequest&) { return false; });
        server_.addGatedPage("/account", [](const HTTPRequest&) { return false; }, "/login");
        server_.setAvailableLanguages({"en"});  // builds "/" from the template and its components
        server_.setPort(0);
        server_.setWorkerThreadCount(2);
        server_.setHttpIdleTimeout(1);
        server_.setHttpRequestTimeout(1);
        server_.setStatusPersistencePath((root_ / "metrics.json").string());
        ASSERT_TRUE(server_.init());
        port_   = server_.getListenPort();
        thread_ = std::thread([this] { server_.start(); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!server_.isRunning() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_TRUE(server_.isRunning());
    }

    void TearDown() override {
        server_.stop();
        const int wake = connectTo(port_);
        if (wake >= 0) {
            close(wake);
        }
        if (thread_.joinable()) {
            thread_.join();
        }
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }

    const std::string     css_ = ".a{color:red}\n" + std::string(4000, ' ');
    std::filesystem::path root_;
    Geruest               server_;
    std::thread           thread_;
    int                   port_{-1};
};

}  // namespace

TEST_F(StaticCompressionTest, VariantsStaySeparateAcrossCacheHits) {
    // Each variant twice: the second request comes from the text cache.
    for (int i = 0; i < 2; ++i) {
        const std::string zipped = httpGet(port_, "/big.css", kGzip);
        EXPECT_EQ(headerValue(zipped, "Content-Encoding"), "gzip");
        EXPECT_EQ(headerValue(zipped, "Vary"), "Accept-Encoding");
        EXPECT_LT(body(zipped).size(), css_.size());
        EXPECT_EQ(headerValue(zipped, "Content-Length"), std::to_string(body(zipped).size()));
        EXPECT_EQ(gunzip(body(zipped)), css_);

        const std::string plain = httpGet(port_, "/big.css");
        EXPECT_EQ(headerValue(plain, "Content-Encoding"), "");
        EXPECT_EQ(headerValue(plain, "Vary"), "Accept-Encoding");
        EXPECT_EQ(body(plain), css_);

        EXPECT_NE(headerValue(plain, "ETag"), headerValue(zipped, "ETag"));
    }
}

TEST_F(StaticCompressionTest, HtmlIsCompressed) {
    const std::string response = httpGet(port_, "/", kGzip);
    EXPECT_EQ(headerValue(response, "Content-Encoding"), "gzip");
    EXPECT_NE(gunzip(body(response)).find(std::string(4000, 'a')), std::string::npos);
}

TEST_F(StaticCompressionTest, NoCommentsWhenGzipIsRequestedFirst) {
    const std::string zipped = gunzip(body(httpGet(port_, "/", kGzip)));
    const std::string plain = body(httpGet(port_, "/"));
    EXPECT_NE(plain.find("<header>Title</header>"), std::string::npos);
    EXPECT_EQ(plain.find("<!--"), std::string::npos);
    EXPECT_EQ(zipped, plain);
}

TEST_F(StaticCompressionTest, NoCommentsWhenPlainIsRequestedFirst) {
    const std::string plain = body(httpGet(port_, "/"));
    const std::string zipped = gunzip(body(httpGet(port_, "/", kGzip)));
    EXPECT_NE(plain.find("<header>Title</header>"), std::string::npos);
    EXPECT_EQ(plain.find("<!--"), std::string::npos);
    EXPECT_EQ(zipped, plain);
}

TEST_F(StaticCompressionTest, RevalidatesGzipVariant) {
    const std::string etag = headerValue(httpGet(port_, "/big.css", kGzip), "ETag");
    ASSERT_FALSE(etag.empty());
    const std::string response = httpGet(port_, "/big.css", kGzip + ("If-None-Match: " + etag + "\r\n"));
    EXPECT_EQ(response.rfind("HTTP/1.1 304", 0), 0u);
    EXPECT_EQ(headerValue(response, "Vary"), "Accept-Encoding");
}

TEST_F(StaticCompressionTest, SmallFileStaysPlain) {
    const std::string response = httpGet(port_, "/small.css", kGzip);
    EXPECT_EQ(headerValue(response, "Content-Encoding"), "");
    EXPECT_EQ(body(response), "body{}");
}

TEST_F(StaticCompressionTest, GatedPageWithoutRedirectLooksMissing) {
    const std::string denied  = httpGet(port_, "/members/list");
    const std::string missing = httpGet(port_, "/nothing/here");

    EXPECT_EQ(denied.rfind("HTTP/1.1 404", 0), 0u) << denied;
    EXPECT_EQ(denied, missing);
    EXPECT_EQ(httpGet(port_, "/account").rfind("HTTP/1.1 302", 0), 0u);
}

TEST_F(StaticCompressionTest, BasicAuthCoversFilesAndRoutes) {
    const std::string credentials = "Authorization: Basic dXNlcjpwdw==\r\n";  // user:pw

    for (const char* path : {"/report.txt", "/api/admin"}) {
        EXPECT_EQ(httpGet(port_, path).rfind("HTTP/1.1 401", 0), 0u) << path;
        EXPECT_EQ(httpGet(port_, path, credentials).rfind("HTTP/1.1 200", 0), 0u) << path;
    }
    EXPECT_EQ(headerValue(httpGet(port_, "/report.txt", credentials), "Cache-Control"), "private, no-cache");
}

TEST_F(StaticCompressionTest, ConnectionsThatSendNoCompleteRequestAreClosed) {
    for (const std::string& sent : {std::string(), std::string("GET / HTTP/1.1\r\nHost: x\r\n")}) {
        const int fd = connectTo(port_);
        ASSERT_GE(fd, 0);
        ASSERT_TRUE(sendAll(fd, sent.data(), sent.size()));

        char byte = 0;
        EXPECT_EQ(::recv(fd, &byte, 1, 0), 0) << sent;  // closed by the server, not by our own 5 s limit
        close(fd);
    }
}

TEST(ConnectionLimit, CountsPerAddressAndSkipsExemptOnes) {
    IpConnectionLimiter limiter;
    limiter.limit = 2;

    using Result = IpConnectionLimiter::Result;
    EXPECT_EQ(limiter.acquire("10.0.0.1"), Result::Accepted);
    EXPECT_EQ(limiter.acquire("10.0.0.1"), Result::Accepted);
    EXPECT_EQ(limiter.acquire("10.0.0.1"), Result::FirstRefusal);
    EXPECT_EQ(limiter.acquire("10.0.0.1"), Result::Refused);
    EXPECT_EQ(limiter.acquire("10.0.0.2"), Result::Accepted);

    limiter.release("10.0.0.1");
    EXPECT_EQ(limiter.acquire("10.0.0.1"), Result::Accepted);

    for (int i = 0; i < 10; ++i) {
        EXPECT_EQ(limiter.acquire("127.0.0.1"), Result::Accepted);
    }
}

TEST(ConnectionLimit, RefusesExtraConnectionsAndFreesClosedOnes) {
    Geruest server;
    server.setPort(0);
    server.setWorkerThreadCount(2);
    server.setMaxConnectionsPerIP(2);
    server.setConnectionLimitExemptIPs({});  // the test client is on loopback
    server.addRoute("/ping", [](const HTTPRequest&) { return HTTPResponse("200 OK"); });
    server.setStatusPersistencePath(
        (std::filesystem::temp_directory_path() / "geruest_limit_metrics.json").string());
    ASSERT_TRUE(server.init());
    const int port = server.getListenPort();
    std::thread thread([&server] { server.start(); });

    const int first  = connectTo(port);
    const int second = connectTo(port);
    EXPECT_EQ(httpGet(port, "/ping").rfind("HTTP/1.1 429", 0), 0u);

    close(first);
    // The server notices the closed connection asynchronously.
    std::string response;
    for (int attempt = 0; attempt < 200 && response.rfind("HTTP/1.1 200", 0) != 0; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        response = httpGet(port, "/ping");
    }
    EXPECT_EQ(response.rfind("HTTP/1.1 200", 0), 0u) << response;

    close(second);
    server.stop();
    thread.join();
}
