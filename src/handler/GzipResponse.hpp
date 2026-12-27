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

/** Gzip the body if it is a large enough text type and gets smaller. */
void compressResponse(HTTPResponse& response);

/** compressResponse, only when the client accepts gzip. */
void applyResponseCompression(HTTPResponse& response, const HTTPRequest* request);

}  // namespace geruest

#endif  // GERUEST_GZIPRESPONSE_HPP
