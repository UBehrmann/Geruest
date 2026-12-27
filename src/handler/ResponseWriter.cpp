/**
 * @file ResponseWriter.cpp
 */

#include "ResponseWriter.hpp"

#include "Handler.hpp"

#include <boost/asio/buffer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string_view>
#include <vector>
#ifdef __linux__
#include <fcntl.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "geruest/BuildConfig.hpp"
#include "modules/ModuleHooks.hpp"
#include "data/TextResponseCache.hpp"
#include "data/ServerData.hpp"
#include "handler/GzipResponse.hpp"
#include "handler/StaticFileResolver.hpp"
#include "handler/StaticHttpCache.hpp"

namespace geruest {
namespace {

std::atomic<uint64_t> gSendfileHitCount{0};
std::atomic<uint64_t> gSendfileFallbackCount{0};

std::string extensionFromContentPath(const std::string& contentPath) {
    const std::size_t slash = contentPath.find_last_of('/');
    const std::string filePart = slash == std::string::npos ? contentPath : contentPath.substr(slash);
    return StaticFileResolver::getExtension(filePart);
}

StaticCacheHeaders buildTextValidators(const ServerData& serverData, const std::string& contentType,
                                       const std::string& contentPath, bool perRequestPrivate,
                                       std::string_view body) {
    StaticCacheHeaders headers = resolveStaticCacheHeaders(serverData, contentType,
                                                           extensionFromContentPath(contentPath), perRequestPrivate);
    headers.etag = makeEtagFromBody(body);
    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(contentPath, ec);
    if (!ec) {
        headers.lastModified = formatHttpDate(mtime);
    }
    return headers;
}

StaticCacheHeaders buildFileValidators(const ServerData& serverData, const std::string& contentType,
                                       const std::string& contentPath, bool perRequestPrivate,
                                       std::uintmax_t fileSize) {
    StaticCacheHeaders headers = resolveStaticCacheHeaders(serverData, contentType,
                                                           extensionFromContentPath(contentPath), perRequestPrivate);
    headers.etag = makeEtagFromFile(contentPath, fileSize);
    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(contentPath, ec);
    if (!ec) {
        headers.lastModified = formatHttpDate(mtime);
    }
    return headers;
}

}  // namespace

ResponseWriter::ResponseWriter(boost::asio::ip::tcp::socket& socket, std::chrono::seconds writeTimeout)
    : socket_(socket), writeTimeout_(writeTimeout), deadline_(socket) {}

boost::asio::awaitable<bool> ResponseWriter::sendSocketAsync(const char* bufferToSend, size_t size) {
    // Every response starts with "HTTP/1.x NNN"; 1xx (100 Continue, 101 Switching) is not a final status.
    if (outcome_.status == 0 && size >= 12 && std::string_view(bufferToSend, 7) == "HTTP/1." &&
        bufferToSend[8] == ' ') {
        const std::string_view digits(bufferToSend + 9, 3);
        if (std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }) &&
            digits[0] >= '2') {
            outcome_.status = (digits[0] - '0') * 100 + (digits[1] - '0') * 10 + (digits[2] - '0');
        }
    }

    size_t startPos = 0;
    while (startPos < size) {
        const size_t chunkSize = std::min(HttpFraming::kBufferSize, size - startPos);
        try {
            deadline_.arm(writeTimeout_);
            co_await boost::asio::async_write(socket_, boost::asio::buffer(bufferToSend + startPos, chunkSize),
                                              boost::asio::use_awaitable);
            deadline_.disarm();
        } catch (const boost::system::system_error&) {
            deadline_.disarm();
            outcome_.writeFailed = true;
            co_return false;
        }
        startPos += chunkSize;
    }
    co_return true;
}

boost::asio::awaitable<bool> ResponseWriter::sendFileBodyZeroCopyAsync(const std::string& contentPath,
                                                                       size_t fileSize) {
#ifndef __linux__
    (void)contentPath;
    (void)fileSize;
    co_return false;
#else
    const int fileFd = ::open(contentPath.c_str(), O_RDONLY);
    if (fileFd < 0) {
        co_return false;
    }

    struct stat st {};
    if (::fstat(fileFd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fileFd);
        co_return false;
    }

    const int socketFd = socket_.native_handle();
    off_t   offset = 0;
    size_t  remaining = fileSize;

    while (remaining > 0) {
        const size_t toSend = std::min(remaining, static_cast<size_t>(SSIZE_MAX));
        const ssize_t sent = ::sendfile(socketFd, fileFd, &offset, toSend);

        if (sent > 0) {
            remaining -= static_cast<size_t>(sent);
            continue;
        }

        if (sent == 0) {
            break;
        }

        if (errno == EINTR) {
            continue;
        }

        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            try {
                deadline_.arm(writeTimeout_);
                co_await socket_.async_wait(boost::asio::ip::tcp::socket::wait_write, boost::asio::use_awaitable);
                deadline_.disarm();
                continue;
            } catch (const boost::system::system_error&) {
                deadline_.disarm();
                ::close(fileFd);
                outcome_.writeFailed = true;
                co_return false;
            }
        }

        ::close(fileFd);
        outcome_.writeFailed = true;
        co_return false;
    }

    ::close(fileFd);
    co_return remaining == 0;
#endif
}

boost::asio::awaitable<void> ResponseWriter::sendResponseAsync(const std::string& status,
                                                               const std::string& contentType,
                                                               const std::string& content,
                                                               const std::function<void(const std::string&)>& logError) {
    HTTPResponse hdr(status);
    hdr.setHeader("Content-Type", contentType);
    hdr.setHeader("Content-Length", std::to_string(content.size()));
    hdr.serializeTo(responseScratch_);
    responseScratch_ += content;

    if (!co_await sendSocketAsync(responseScratch_.data(), responseScratch_.size())) {
        logError("Failed to send response: " + status);
    }
    co_return;
}

boost::asio::awaitable<void> ResponseWriter::sendNotFoundResponseAsync(HTTPRequest* httpRequest, Handler& host) {
    if (httpRequest != nullptr) {
        host.sendToLoggerError("404 route miss. path=" + httpRequest->getPathString() +
                               " request_line=" + httpRequest->getRawRequestLine());
    } else {
        host.sendToLoggerError("404 route miss. null request context");
    }
    if (host.serverData.hasNotFoundPage() && httpRequest != nullptr) {
        std::string notFoundPath = host.serverData.getNotFoundPage();
        if (!notFoundPath.empty() && notFoundPath[0] != '/') {
            notFoundPath = "/" + notFoundPath;
        }

        if (host.serverData.hasLanguages()) {
            notFoundPath = host.serverData.localizePathWithRequestLanguage(notFoundPath, httpRequest->getPathString());
        }

        const std::string extension = StaticFileResolver::getExtension(notFoundPath);
        const std::string contentType = StaticFileResolver::getContentType(extension);
        std::string       resolvedNotFoundPath = notFoundPath;

        if (!(std::filesystem::path(resolvedNotFoundPath).is_absolute() &&
              std::filesystem::exists(resolvedNotFoundPath))) {
            resolvedNotFoundPath = host.fileResolver_.buildPath(notFoundPath, extension, *httpRequest);
        }

        if (!resolvedNotFoundPath.empty()) {
            if (contentType == "text/html" || contentType == "text/javascript" || contentType == "text/css") {
                const std::optional<std::string> body =
                    modules::processTextContent(contentType, resolvedNotFoundPath, host.serverData);

                if (body.has_value() && !body->empty()) {
                    co_await sendResponseAsync("404 Not Found", contentType, *body,
                                               [ &host ](const std::string& msg) { host.sendToLoggerError(msg); });
                    co_return;
                }
            } else {
                std::ifstream file(resolvedNotFoundPath, std::ios::binary);
                if (file.is_open()) {
                    std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
                    co_await sendResponseAsync("404 Not Found", contentType, content,
                                               [ &host ](const std::string& msg) { host.sendToLoggerError(msg); });
                    co_return;
                }
            }
        }

        host.sendToLoggerError("Configured 404 page could not be loaded: " + host.serverData.getNotFoundPage());
    }

    co_await sendResponseAsync("404 Not Found", "text/html", "<html><body><h1>404 Not Found</h1></body></html>",
                               [ &host ](const std::string& msg) { host.sendToLoggerError(msg); });
    co_return;
}

boost::asio::awaitable<void> ResponseWriter::sendServiceUnavailableResponseAsync(const std::string& why,
                                                                                 Handler& host) {
    host.serverData.metrics().add(ServerMetrics::Counter::FileOpenFailures);
    host.sendToLoggerError("Service unavailable while serving file: " + why);
    co_await sendResponseAsync("503 Service Unavailable", "text/plain",
                               "Service temporarily unavailable. Please retry.\n",
                               [ &host ](const std::string& msg) { host.sendToLoggerError(msg); });
    co_return;
}

boost::asio::awaitable<void> ResponseWriter::sendNotModifiedAsync(const StaticCacheHeaders& headers, Handler& host) {
    HTTPResponse response("304 Not Modified");
    applyCacheHeaders(response, headers);
    response.serializeTo(responseScratch_);
    if (!co_await sendSocketAsync(responseScratch_.data(), responseScratch_.size())) {
        host.sendToLoggerError("Failed to send 304 Not Modified");
    }
    co_return;
}

boost::asio::awaitable<bool> ResponseWriter::sendBinaryFileHeaderAsync(const std::string& status,
                                                                     const std::string& contentType,
                                                                     const StaticCacheHeaders& headers, size_t fileSize,
                                                                     Handler& host) {
    HTTPResponse response(status);
    response.setHeader("Content-Type", contentType);
    response.setHeader("Content-Length", std::to_string(fileSize));
    applyCacheHeaders(response, headers);
    response.serializeTo(responseScratch_);
    const bool ok = co_await sendSocketAsync(responseScratch_.data(), responseScratch_.size());
    if (!ok) {
        host.sendToLoggerError("Failed to send binary file header");
    }
    co_return ok;
}

boost::asio::awaitable<void> ResponseWriter::sendFileAsync(const std::string& contentType,
                                                           const std::string& contentPath, HTTPRequest* httpRequest,
                                                           Handler& host) {
    char bufferToSend[HttpFraming::kBufferSize];

    const std::vector<std::string> accessPaths =
        httpRequest != nullptr ? host.fileResolver_.accessPaths(httpRequest->getPathString(), contentPath)
                               : std::vector<std::string>{};

    if (contentType == "text/html" || contentType == "text/javascript" || contentType == "text/css") {
        // Plain and gzip variants are cached separately, each with its own ETag.
        const std::string plainKey = TextResponseCache::makeKey(contentType, contentPath);
        const std::string gzipKey = plainKey + "|gzip";
        const bool        wantsGzip = requestAcceptsGzip(httpRequest);
        const std::string& cacheKey = wantsGzip ? gzipKey : plainKey;
        std::vector<std::string> authPaths = accessPaths;
        std::optional<ResolvedPageGate> pageGate;
        const auto findGate = [&pageGate, &host](const std::vector<std::string>& paths) {
            for (const std::string& path : paths) {
                if (pageGate.has_value()) {
                    return;
                }
                pageGate = host.serverData.findResolvedPageGate(path);
            }
        };

        PageAccessDenyStyle denyStyle = PageAccessDenyStyle::Redirect;
        if (contentType == "text/html") {
            findGate(accessPaths);
        } else {
            // A merged bundle inherits the access rules of the page it was built from.
            denyStyle = PageAccessDenyStyle::Forbidden;
            for (const std::string& path : accessPaths) {
                const std::optional<std::string> owner = host.serverData.findMergedAssetOwnerPagePath(path);
                if (owner.has_value()) {
                    const std::vector<std::string> ownerPaths = host.serverData.pageAliases(*owner);
                    findGate(ownerPaths);
                    authPaths.insert(authPaths.end(), ownerPaths.begin(), ownerPaths.end());
                    break;
                }
            }
        }

        const bool perRequestText =
            httpRequest != nullptr && (pageGate.has_value() || host.serverData.requiresBasicAuth(authPaths));

        if (perRequestText &&
            !co_await host.enforcePageAccessAsync(*httpRequest, authPaths, pageGate, denyStyle)) {
            co_return;
        }

        if (!perRequestText) {
            const TextCacheLookup cached = host.serverData.textResponseCache().lookup(
                cacheKey, contentPath, httpRequest, host.serverData.isDevMode(),
                host.serverData.getTextResponseCacheMaxEntryBytes(), host.serverData.getTextResponseCacheMaxTotalBytes());
            if (cached.notModified) {
                StaticCacheHeaders validators =
                    resolveStaticCacheHeaders(host.serverData, contentType, extensionFromContentPath(contentPath), false);
                validators.etag = cached.etag;
                validators.lastModified = cached.lastModified;
                validators.varyAcceptEncoding = true;
                co_await sendNotModifiedAsync(validators, host);
                co_return;
            }
            if (cached.payload) {
                if (!co_await sendSocketAsync(cached.payload->data(), cached.payload->size())) {
                    host.sendToLoggerError("Failed to send cached file: " + contentPath);
                }
                co_return;
            }
        }

        const std::optional<std::string> processed =
            modules::processTextContent(contentType, contentPath, host.serverData);

        if (!processed.has_value()) {
            co_await sendNotFoundResponseAsync(httpRequest, host);
            co_return;
        }

        if (processed->empty()) {
            if (!contentPath.empty() && std::filesystem::exists(contentPath)) {
                co_await sendServiceUnavailableResponseAsync(contentPath, host);
            } else {
                co_await sendNotFoundResponseAsync(httpRequest, host);
            }
            co_return;
        }

        // Build once: both variants encode this same output. Building again can give a different
        // result, because the first build saves the page that the next one starts from.
        HTTPResponse plainResponse("200 OK");
        plainResponse.setHeader("Content-Type", contentType);
        plainResponse.setBody(*processed);
        HTTPResponse gzipResponse = plainResponse;
        if (wantsGzip || !perRequestText) {
            compressResponse(gzipResponse);
        }

        // Serializes one variant into responseScratch_ and caches it. The ETag comes from the body
        // actually sent, so it differs between plain and gzip.
        const auto prepare = [&](HTTPResponse& response, const std::string& key) {
            StaticCacheHeaders headers = buildTextValidators(host.serverData, contentType, contentPath,
                                                             perRequestText, response.getBody());
            headers.varyAcceptEncoding = true;
            applyCacheHeaders(response, headers);
            response.serializeTo(responseScratch_);
            if (!perRequestText) {
                host.serverData.textResponseCache().store(key, contentPath, responseScratch_, headers.etag,
                                                          headers.lastModified, host.serverData.isDevMode(),
                                                          host.serverData.getTextResponseCacheMaxEntryBytes(),
                                                          host.serverData.getTextResponseCacheMaxTotalBytes());
            }
            return headers;
        };

        // The other variant first, so that responseScratch_ ends up holding the requested one.
        if (!perRequestText) {
            prepare(wantsGzip ? plainResponse : gzipResponse, wantsGzip ? plainKey : gzipKey);
        }
        const StaticCacheHeaders validators = prepare(wantsGzip ? gzipResponse : plainResponse, cacheKey);
        if (httpRequest != nullptr && matchesNotModified(*httpRequest, validators)) {
            co_await sendNotModifiedAsync(validators, host);
            co_return;
        }

        if (!co_await sendSocketAsync(responseScratch_.data(), responseScratch_.size())) {
            host.sendToLoggerError("Failed to send file: " + contentPath);
        }

    } else {
        const bool isProtected = httpRequest != nullptr && host.serverData.requiresBasicAuth(accessPaths);
        if (isProtected && !co_await host.enforcePageAccessAsync(*httpRequest, accessPaths, std::nullopt,
                                                                 PageAccessDenyStyle::Forbidden)) {
            co_return;
        }

#if GERUEST_ENABLE_ASSETS
        if (contentType == "image/webp" && host.serverData.isDevMode() && host.serverData.getWebPConversion()) {
            auto cachedWebP = host.serverData.devAssetCache().getWebP(contentPath);
            if (cachedWebP && !cachedWebP->empty()) {
                StaticCacheHeaders validators =
                    resolveStaticCacheHeaders(host.serverData, contentType, extensionFromContentPath(contentPath), isProtected);
                validators.etag = makeEtagFromBody(std::string_view(
                    reinterpret_cast<const char*>(cachedWebP->data()), cachedWebP->size()));
                if (httpRequest != nullptr && matchesNotModified(*httpRequest, validators)) {
                    co_await sendNotModifiedAsync(validators, host);
                    co_return;
                }

                if (!co_await sendBinaryFileHeaderAsync("200 OK", contentType, validators, cachedWebP->size(), host)) {
                    co_return;
                }

                if (!co_await sendSocketAsync(reinterpret_cast<const char*>(cachedWebP->data()), cachedWebP->size())) {
                    host.sendToLoggerError("Failed to send cached WebP data: " + contentPath);
                }
                co_return;
            }
        }
#endif

        std::error_code fsErr;
        const uintmax_t fileSizeRaw = std::filesystem::file_size(contentPath, fsErr);
        if (!fsErr && fileSizeRaw <= static_cast<uintmax_t>(SIZE_MAX)) {
            const size_t fileSize = static_cast<size_t>(fileSizeRaw);
            const StaticCacheHeaders validators =
                buildFileValidators(host.serverData, contentType, contentPath, isProtected, fileSize);
            if (httpRequest != nullptr && matchesNotModified(*httpRequest, validators)) {
                co_await sendNotModifiedAsync(validators, host);
                co_return;
            }

            if (!co_await sendBinaryFileHeaderAsync("200 OK", contentType, validators, fileSize, host)) {
                co_return;
            }

            if (co_await sendFileBodyZeroCopyAsync(contentPath, fileSize)) {
                ++gSendfileHitCount;
                co_return;
            }

            ++gSendfileFallbackCount;
            host.sendToLoggerError("Zero-copy sendfile failed after header write: " + contentPath);
            co_return;
        }

        std::ifstream file(contentPath, std::ios::binary);

        if (!file.is_open()) {
            if (contentType == "image/webp" && host.serverData.getWebPConversion()) {
                std::string basePath = contentPath;
                size_t      dotPos = basePath.find_last_of('.');
                if (dotPos != std::string::npos) {
                    basePath = basePath.substr(0, dotPos);
                }

                std::string              sourcePath;
                std::vector<std::string> extensions = {".jpg", ".jpeg", ".png"};

                for (const auto& ext : extensions) {
                    if (std::filesystem::exists(basePath + ext)) {
                        sourcePath = basePath + ext;
                        break;
                    }
                }

                if (!sourcePath.empty()) {
                    bool cacheOnly = host.serverData.isDevMode();
                    if (modules::convertWebpImage(sourcePath, contentPath, cacheOnly,
                                                  host.serverData.getWebPQuality())) {
                        if (cacheOnly) {
                            auto webpData = host.serverData.devAssetCache().getWebP(contentPath);
                            if (webpData && !webpData->empty()) {
                                StaticCacheHeaders validators = resolveStaticCacheHeaders(
                                    host.serverData, contentType, extensionFromContentPath(contentPath), isProtected);
                                validators.etag = makeEtagFromBody(std::string_view(
                                    reinterpret_cast<const char*>(webpData->data()), webpData->size()));
                                if (httpRequest != nullptr && matchesNotModified(*httpRequest, validators)) {
                                    co_await sendNotModifiedAsync(validators, host);
                                    co_return;
                                }

                                if (!co_await sendBinaryFileHeaderAsync("200 OK", contentType, validators,
                                                                        webpData->size(), host)) {
                                    co_return;
                                }

                                if (!co_await sendSocketAsync(reinterpret_cast<const char*>(webpData->data()),
                                                              webpData->size())) {
                                    host.sendToLoggerError("Failed to send on-demand WebP data: " + contentPath);
                                }
                                co_return;
                            }
                        } else {
                            file.open(contentPath, std::ios::binary);
                        }
                    } else {
                        host.sendToLoggerError("WebP conversion failed for " + sourcePath +
                                               ", serving original format instead");
                        std::ifstream origFile(sourcePath, std::ios::binary);
                        if (origFile.is_open()) {
                            origFile.seekg(0, std::ios::end);
                            size_t origSize = static_cast<size_t>(origFile.tellg());
                            origFile.seekg(0, std::ios::beg);

                            const std::string origType =
                                StaticFileResolver::getContentType(StaticFileResolver::getExtension(sourcePath));
                            const StaticCacheHeaders validators =
                                buildFileValidators(host.serverData, origType, sourcePath, isProtected, origSize);
                            if (httpRequest != nullptr && matchesNotModified(*httpRequest, validators)) {
                                co_await sendNotModifiedAsync(validators, host);
                                co_return;
                            }

                            if (!co_await sendBinaryFileHeaderAsync("200 OK", origType, validators, origSize, host)) {
                                co_return;
                            }
                            char fallbackBuf[HttpFraming::kBufferSize];
                            while (!origFile.eof()) {
                                origFile.read(fallbackBuf, HttpFraming::kBufferSize);
                                if (!co_await sendSocketAsync(fallbackBuf, static_cast<size_t>(origFile.gcount()))) {
                                    host.sendToLoggerError("Failed to send fallback image data: " + sourcePath);
                                    break;
                                }
                            }
                        } else if (std::filesystem::exists(sourcePath)) {
                            co_await sendServiceUnavailableResponseAsync(sourcePath, host);
                        }
                        co_return;
                    }
                }
            }

            if (!file.is_open()) {
                if (!contentPath.empty() && std::filesystem::exists(contentPath)) {
                    co_await sendServiceUnavailableResponseAsync(contentPath, host);
                } else {
                    host.sendToLogger("File not found: " + contentPath);
                    co_await sendNotFoundResponseAsync(httpRequest, host);
                }
                co_return;
            }
        }

        file.seekg(0, std::ios::end);
        size_t fileSize = static_cast<size_t>(file.tellg());
        file.seekg(0, std::ios::beg);

        const StaticCacheHeaders validators =
            buildFileValidators(host.serverData, contentType, contentPath, isProtected, fileSize);
        if (httpRequest != nullptr && matchesNotModified(*httpRequest, validators)) {
            co_await sendNotModifiedAsync(validators, host);
            file.close();
            co_return;
        }

        if (!co_await sendBinaryFileHeaderAsync("200 OK", contentType, validators, fileSize, host)) {
            file.close();
            co_return;
        }

        while (!file.eof()) {
            file.read(bufferToSend, HttpFraming::kBufferSize);
            if (!co_await sendSocketAsync(bufferToSend, static_cast<size_t>(file.gcount()))) {
                host.sendToLoggerError("Failed to send binary file chunk: " + contentPath);
                break;
            }
        }

        file.close();
    }
    co_return;
}

}  // namespace geruest
