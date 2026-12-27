/**
 * @file GzipResponse.hpp
 * @brief Optional gzip Content-Encoding for HTTP responses.
 */

#ifndef GERUEST_GZIPRESPONSE_HPP
#define GERUEST_GZIPRESPONSE_HPP

namespace geruest {

class HTTPRequest;
class HTTPResponse;

/** True when the request's Accept-Encoding lists gzip. */
bool requestAcceptsGzip(const HTTPRequest* request);

/** Compress response body when client accepts gzip and payload is large enough. */
void applyResponseCompression(HTTPResponse& response, const HTTPRequest* request);

}  // namespace geruest

#endif  // GERUEST_GZIPRESPONSE_HPP
