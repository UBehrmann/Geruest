/**
 * @file Geruest.hpp
 * @date 03.07.2025
 *
 * @author Urs Behrmann
 *
 * @brief
 */

#ifndef GERUEST_GERUEST_HPP
#define GERUEST_GERUEST_HPP

// ponytail: full server API; new projects should prefer #include <geruest/Geruest.hpp> (umbrella).

#include "geruest/BuildConfig.hpp"

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>  // For close

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>

#include <atomic>
#include <chrono>
#include <cstring>  // For memset
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "data/HTTPRequest.hpp"
#include "data/HTTPResponse.hpp"
#include "data/ServerTypes.hpp"
#include "data/CorsConfig.hpp"
#include "data/ServerData.hpp"
#include "parser/JSONParser.hpp"
#include "config/ConfigLoader.hpp"
#include "database/DatabaseClient.hpp"
#include "server/IpConnectionLimiter.hpp"
#if GERUEST_ENABLE_WEBSOCKET
#include "server/WebSocket.hpp"
#endif
#if GERUEST_HAS_CURL && GERUEST_ENABLE_EMAIL
#include "email/EmailSender.hpp"
#endif

// Constants removed — use HttpFraming::kBufferSize for buffer sizing.

namespace geruest {

class HttpSession;
class Geruest;
enum class DatabaseBackend { None, Postgres, Sqlite };

namespace email {
void applyFromConfigLoader(Geruest& server);
void ensureEmailModuleRegistered();
}

class Geruest {
    friend class HttpSession;
    friend void email::applyFromConfigLoader(Geruest&);

   public:
    Geruest();
    ~Geruest();

    void setPort(int port);

    void setHostname(const std::string& hostname);

    void setBindAddress(const std::string& address);

    /**
     * @brief Register an HTTP route handler (sync or async), optionally with an access gate.
     * @param path Route path (supports '*' wildcard)
     * @param handler Sync handler returning HTTPResponse, or async coroutine handler (AsyncResponse)
     * @param gate Optional gate returning true to allow access, false for 403 Forbidden.
     *             Sync routes: sync or async gate. Async routes: async gate only (`AsyncRouteGateHandler`).
     * @note When sync and async handlers share the same path pattern, the async handler wins at dispatch.
     */
    void addRoute(const std::string& path, RouteHandler handler);
    void addRoute(const std::string& path, AsyncRouteHandler handler);
    void addRoute(const std::string& path, RouteHandler handler, RouteGateHandler gate);
    void addRoute(const std::string& path, RouteHandler handler, AsyncRouteGateHandler gate);
    void addRoute(const std::string& path, AsyncRouteHandler handler, AsyncRouteGateHandler gate);
#if GERUEST_ENABLE_WEBSOCKET
    /**
     * @brief Register a WebSocket route handler (coroutine or callback API), optionally with an access gate.
     * @param path Route path (supports '*' wildcard)
     * @param handler Coroutine handler or callback `WebSocketRoute`
     * @param gate Optional gate returning true to allow the upgrade, false for 403 Forbidden before handshake.
     */
    void addRouteWebSocket(const std::string& path, WebSocketHandler handler);
    void addRouteWebSocket(const std::string& path, WebSocketRoute route);
    void addRouteWebSocket(const std::string& path, WebSocketHandler handler, RouteGateHandler gate);
    void addRouteWebSocket(const std::string& path, WebSocketHandler handler, AsyncRouteGateHandler gate);
    void addRouteWebSocket(const std::string& path, WebSocketRoute route, RouteGateHandler gate);
    void addRouteWebSocket(const std::string& path, WebSocketRoute route, AsyncRouteGateHandler gate);

    void setWebSocketMaxMessageBytes(size_t bytes);
    void setWebSocketMaxFrameBytes(size_t bytes);
    void setWebSocketIdleTimeout(int seconds);
    void setWebSocketPingInterval(int seconds);
    void addWebSocketSubprotocol(const std::string& name);
    /**
     * Other sites whose pages may open WebSockets, e.g. "https://app.example.com"; "*" allows all.
     * Pages from the server's own host are always allowed.
     */
    void setWebSocketAllowedOrigins(const std::vector<std::string>& origins);
#endif
    void setDatabaseBackend(DatabaseBackend backend);
    void setDatabasePoolSize(size_t size);
    void setSqliteExecutorThreadCount(size_t count);
#if GERUEST_HAS_LIBPQ
    void configurePostgres(const db::PostgresConfig& config);
#endif
#if GERUEST_HAS_SQLITE
    void configureSqlite(const db::SqliteConfig& config);
#endif

    /** Shared database pool (null if backend unset or misconfigured). Valid after loadConfig(). */
    std::shared_ptr<db::DatabaseClient> database() const { return serverData.getDatabaseClient(); }

    /**
     * @brief Add a redirect from one route to another route or URL.
     * @param from Source route pattern (supports '*' wildcard)
     * @param to Target route or external URL. If it contains '*', the wildcard capture is forwarded.
     * @param status Redirect status code (301 or 302, default: 301)
     */
    void addRedirect(const std::string& from, const std::string& to, int status = 301);

    /**
     * @brief Add multiple redirects with a shared status code.
     * @param redirects Mapping of source route pattern to target route/URL
     * @param status Redirect status code (301 or 302, default: 301)
     */
    void addRedirects(const std::unordered_map<std::string, std::string>& redirects, int status = 301);

    void addRoot(const std::string& root);

    /**
     * @brief Set a custom page path for 404 responses (e.g. "/404.html").
     * @note Should be called before init() or start()
     */
    void set404(const std::string& path);

    /**
     * @brief Sets the available languages for the server.
     * @param languages Vector of language codes (e.g., {"en", "de", "fr"})
     * @note The first language will be used as the default. If empty, no language routing.
     * @note Must be called before init() or start()
     */
    void setAvailableLanguages(const std::vector<std::string>& languages);

    /**
     * @brief Enable or disable automatic CSS/JS asset merging per page.
     * 
     * When enabled (true), the HTMLBuilder scans each HTML template for:
     * - <link rel="stylesheet" href="..."> tags
     * - <script src="..."></script> tags
     * 
     * It then:
     * 1. Extracts all referenced CSS and JS files
     * 2. Merges them into single files (page_name.css, page_name.js)
     * 3. Replaces the original tags with single includes
     * 
     * When disabled (false), assets are served individually as specified in HTML.
     * 
     * Benefits of merging:
     * - Reduces network requests per page (1 CSS + 1 JS instead of many)
     * - Automatically updates when HTML templates change
     * - No manual configuration files needed
     * 
     * @param enabled true to merge assets, false to serve individually (default: false)
     * @note Must be called before init() or start()
     */
    void setMergeAssets(bool enabled);

    /**
     * @brief Enable automatic CSS/JS asset merging (alias for setMergeAssets(true))
     * 
     * Convenience method that follows the same pattern as enableDevMode().
     * @see setMergeAssets for detailed behavior description
     */
    void enableMergeAssets();

    /**
     * @brief Enable or disable automatic PNG/JPG to WebP conversion.
     * 
     * When enabled, the HTMLBuilder scans each HTML template for:
     * - <img src="..."> tags with .png, .jpg, .jpeg extensions
     * - CSS url() references with .png, .jpg, .jpeg extensions
     * 
     * It then:
     * 1. Extracts all referenced image paths
     * 2. Converts them to WebP format (using libwebp)
     * 3. Replaces the original references with .webp extensions
     * 
     * Behavior depends on mode:
     * - Dev mode: Images are converted on-the-fly and cached in memory
     *             (never saved to disk, regenerated each restart)
     * - Production: Converted images are saved to disk for efficiency
     * 
     * Benefits of WebP conversion:
     * - Significantly smaller file sizes (25-35% smaller than PNG/JPG)
     * - Faster page load times
     * - Automatic format optimization
     * 
     * @param enabled true to convert images to WebP, false to serve original formats
     * @note Must be called before init() or start()
     * @note Requires libwebp library for WebP encoding
     */
    void setWebPConversion(bool enabled);

    /**
     * @brief Enable automatic WebP conversion (alias for setWebPConversion(true))
     * 
     * Convenience method that follows the same pattern as enableDevMode().
     * @see setWebPConversion for detailed behavior description
     */
    void enableWebPConversion();

    /**
     * @brief Set JavaScript obfuscation level
     * 
     * Controls the level of obfuscation applied to JavaScript files:
     * - Level 0: Disabled (default) - no obfuscation
     * - Level 1: Basic - variable/function name mangling + whitespace removal
     * - Level 2: Medium - Level 1 + string encoding + number obfuscation
     * - Level 3: Advanced - Level 2 + dead code injection + control flow obfuscation
     * 
     * Obfuscation behavior:
     * - Only applies when dev mode is OFF (dev mode disables obfuscation)
     * - Obfuscated files are cached on disk for performance
     * - Cache respects expiry time (default: 7 days)
     * - Excluded files (via addObfuscationExclusion) are never obfuscated or merged
     * 
     * @param level Obfuscation level (0-3, default: 0)
     * @note Must be called before init() or start()
     */
    void setObfuscationLevel(unsigned int level);

    /**
     * @brief Set cache expiry time for obfuscated JavaScript files
     * 
     * Determines how long obfuscated JS files are kept on disk before
     * being regenerated. Uses file modification time for checking.
     * 
     * @param days Number of days to cache obfuscated files (default: 7)
     * @note Applies only when obfuscation level > 0 and dev mode is off
     */
    void setObfuscationCacheExpiry(int days);

    /**
     * @brief Exclude a JavaScript file from obfuscation and merging
     * 
     * Files added to the exclusion list will:
     * - NOT be obfuscated (served as-is)
     * - NOT be merged with other JS files
     * - Be served individually when requested
     * 
     * Use this for:
     * - External libraries (jquery.min.js, bootstrap.min.js, etc.)
     * - Already minified/obfuscated code
     * - Third-party scripts that might break if modified
     * 
     * @param filename Exact filename to exclude (e.g., "jquery.min.js")
     * @note Matching is exact - filename must match exactly
     */
    void addObfuscationExclusion(const std::string& filename);

    void addObfuscationPreserveIdent(const std::string& name);
    void addObfuscationExternGlobal(const std::string& name);

    /**
     * Load extern global names from a UTF-8 text file (one per line, # comments).
     * @param pathRelativeToRoot Path relative to server content root
     * @return false if file missing or unreadable
     */
    bool loadObfuscationExternsFile(const std::string& pathRelativeToRoot);

    void setObfuscationStrictUndefined(bool enabled);
    void setObfuscationEmitGlobalThisAssignments(bool enabled);
    void setObfuscationValidateWithAcorn(bool enabled);
    void setObfuscationAutoBracketKeys(bool enabled);

    /**
     * @brief Load configuration from .env file and environment variables
     * 
     * This method loads configuration values following the hierarchy:
     * 1. Code (explicit setter calls) - highest priority, never overwritten
     * 2. .env file values - middle priority
     * 3. Environment variables (getenv) - lowest priority
     * 
     * Supported configuration keys:
     * - PORT (int): Server port (default: 8080)
     * - HOSTNAME (string): Public hostname for URLs/logging (default: "localhost")
     * - BIND_ADDRESS (string): Listen address (IP or hostname; "0.0.0.0" = all IPv4 interfaces; default: "0.0.0.0")
     * - WEBP_CONVERSION (bool): Enable WebP conversion (default: false)
     * - WEBP_QUALITY (float): WebP quality 0-100 (default: 75)
     * - DEV_MODE (bool): Enable development mode (default: false)
     * - MERGE_ASSETS (bool): Enable asset merging (default: false)
     * - WORKER_THREADS (size_t): Number of worker threads (default: CPU cores * 2)
     * - MAX_QUEUE_SIZE (size_t): Maximum concurrent client sessions (default: 500)
     * - MAX_REQUESTS_PER_CONNECTION (size_t): Keep-alive request cap per connection (default: 1000, 0 = unlimited)
     * - ERROR_LOG_CAPACITY (size_t): Entries kept for /status/errors (default: 1000, max: 1000000, 0 = disabled)
     * - TEXT_RESPONSE_CACHE_MAX_ENTRY_BYTES (size_t): Max serialized size per cached html/js/css response (default: 524288)
     * - TEXT_RESPONSE_CACHE_MAX_TOTAL_BYTES (size_t): Max total bytes across all cached text responses (default: 33554432)
     *   Set either to 0 to disable caching new entries (existing entries may remain until eviction/restart).
     * - LOG_LEVEL (string): Log level: "none", "error", "warning", "info", "debug" (default: "error")
     * - OBFUSCATE_PRESERVE (string): Comma-separated identifiers to never rename
     * - OBFUSCATE_EXTERNS (string): Comma-separated global names (host-provided)
     * - OBFUSCATE_EXTERNS_FILE (string): Path under content root with one name per line
     * - OBFUSCATE_STRICT_UNDEFINED (bool): Fail obfuscation on undefined free identifiers
     * - OBFUSCATE_EMIT_GLOBALTHIS (bool): Append globalThis['name']=name for preserved top-level decls
     * - OBFUSCATE_VALIDATE_ACORN (bool): Run optional Acorn parse when node+acorn are installed
     * - OBFUSCATE_AUTO_BRACKET_KEYS (bool): Add static ['id']/[\"id\"] keys to preserve (default: true)
     * 
     * Email Configuration:
     * - SMTP_SERVER (string): SMTP server hostname
     * - SMTP_PORT (int): SMTP port (default: 587)
     * - SMTP_USERNAME (string): SMTP username
     * - SMTP_PASSWORD (string): SMTP password
     * - SMTP_FROM_ADDRESS (string): Email from address
     * - SMTP_USE_TLS (bool): Enable TLS (default: true)
     * - EMAIL_MIN_INTERVAL (int): Min seconds between emails per IP (default: 60)
     * - EMAIL_MAX_PER_IP (size_t): Max emails per IP (default: 10)
     * - EMAIL_TRACKING_DURATION (int): IP tracking duration in seconds (default: 3600)
     * - EMAIL_MAX_QUEUE_SIZE (size_t): Max email queue size (default: 1000)
     * 
     * @param envFilePath Path to .env file (default: ".env")
     * @note Call this before init() or start()
     * @note Only values NOT explicitly set via setters will be loaded from config
     */
    void loadConfig(const std::string& envFilePath = ".env");

    /**
     * @brief Set WebP encoding quality.
     * 
     * Controls the quality/size tradeoff for WebP image conversion.
     * Higher values produce better quality images but larger file sizes.
     * 
     * @param quality Quality value from 0-100 (default: 75)
     *        - 0-50: Low quality, very small files (thumbnails, previews)
     *        - 50-70: Medium quality, good for web backgrounds
     *        - 70-85: High quality, recommended for most images (default: 75)
     *        - 85-100: Near-lossless, for images requiring high fidelity
     * 
     * @note Values outside 0-100 are clamped to the valid range
     * @note Must be called before init() or start() to affect initial conversion
     */
    void setWebPQuality(float quality);

#if GERUEST_ENABLE_ASSETS
    /**
     * @brief Set the maximum pixel dimension for WebP conversion.
     *
     * Images whose longest side (width or height) exceeds this value are
     * downscaled proportionally before encoding.  This is the primary way to
     * control peak memory usage during conversion — a 5120×3413 image decoded
     * to RGBA uses ~49 MB; the same image resized to max-1920 uses ~7 MB.
     *
     * Memory budget estimate: peak ≈ (src_pixels × 3) + (dst_pixels × 3)
     * Example for a 5120×3413 JPEG with maxDimension=1920:
     *   peak ≈ 49 MB (load) + 7 MB (resized) + ~10 MB (encode) ≈ 66 MB
     *
     * @param maxDimension Maximum width or height in pixels (default: 1920).
     *                     Set to 0 to disable automatic resizing.
     */
    void setWebPMaxDimension(int maxDimension);
#endif

    /**
     * @brief Enable development mode for easier debugging and rapid development.
     * 
     * When enabled, development mode:
     * - Sets log level to Debug (shows all logs including verbose information)
     * - Disables file caching (content generated in-memory only)
     * - Disables text response cache (html/js/css rebuilt on every request)
     * - Keeps HTML/CSS/JS comments (easier debugging)
     * 
     * This is particularly useful during development when HTML, CSS, and JS files
     * change frequently, as the generated/merged files won't be saved to disk.
     * Files are regenerated on each request for immediate feedback.
     * 
     * @note Development mode is disabled by default
     * @note Should be disabled in production for better performance
     * @note Must be called before init() or start()
     */
    void enableDevMode();

    /**
     * @brief Sets the number of worker threads in the thread pool.
     * @param count Number of worker threads (default: CPU cores * 2)
     * @note Must be called before init() or start()
     */
    void setWorkerThreadCount(size_t count);

    /**
     * @brief Sets the maximum number of concurrent client connections (connection slots).
     * @param size Cap on simultaneous sessions being served (default: 500). Additional
     *        TCP accepts are closed immediately and counted as queue rejections in /status.
     * @note Must be called before init() or start()
     */
    void setMaxQueueSize(size_t size);

    /**
     * Cap on simultaneous connections from one client address (default 50, 0 = no cap).
     * Further ones get 429. Call before init() or start().
     */
    void setMaxConnectionsPerIP(size_t count);
    /**
     * Addresses the cap does not apply to, typically reverse proxies. Replaces the default,
     * which is the loopback addresses. Call before init() or start().
     */
    void setConnectionLimitExemptIPs(const std::vector<std::string>& ips);

    /**
     * @brief Sets maximum requests handled per keep-alive connection.
     * @param count Request cap per connection (default: 1000). Set to 0 for unlimited.
     * @note Must be called before init() or start()
     */
    void setMaxRequestsPerConnection(size_t count);

    /** Close connections that wait this long for their next request (default 30 s, 0 = never). */
    void setHttpIdleTimeout(int seconds);
    /** Time a client has to send a complete request (default 60 s, 0 = unlimited). */
    void setHttpRequestTimeout(int seconds);
    /** Close connections whose client stops reading for this long (default 60 s, 0 = never). */
    void setHttpWriteTimeout(int seconds);

    /**
     * @brief Max size in bytes of one cached serialized text response (html/js/css). Default 524288 (512 KiB).
     * @param bytes 0 disables caching new entries.
     */
    void setTextResponseCacheMaxEntryBytes(size_t bytes);

    /**
     * @brief Max total bytes for all cached text responses. Default 33554432 (32 MiB).
     * @param bytes 0 disables caching new entries.
     */
    void setTextResponseCacheMaxTotalBytes(size_t bytes);

    /**
     * @brief Browser cache max-age in seconds for static assets (css/js/images). Default 31536000 (1 year).
     */
    void setStaticCacheMaxAge(int seconds);

    /**
     * @brief Browser cache max-age in seconds for HTML pages. Default 0 (must-revalidate each visit).
     */
    void setStaticHtmlCacheMaxAge(int seconds);

    /**
     * @brief Override automatic cache-bust token (?v= in asset URLs). Default: site revision hash at init().
     */
    void setCacheBustToken(const std::string& token);

    // ========== Basic Authentication Methods ==========
    
    /**
     * @brief Enable or disable Basic Authentication globally
     * @param enabled true to enable authentication, false to disable
     * @note When disabled, all pages are accessible without credentials
     */
    void setBasicAuth(bool enabled);

    /**
     * @brief Enable Basic Authentication (alias for setBasicAuth(true))
     * 
     * Convenience method that follows the same pattern as enableDevMode().
     * @see setBasicAuth for detailed behavior description
     */
    void enableBasicAuth();
    
    /**
     * @brief Add a user with credentials for Basic Authentication
     * @param username The username
     * @param password The password (will be hashed with SHA-256 before storage)
     * @note Authentication must be enabled and users must be added for protection to work
     */
    void addBasicAuthUser(const std::string& username, const std::string& password);
    
    /**
     * @brief Add a user with pre-hashed password for Basic Authentication
     * @param username The username
     * @param hashedPassword SHA-256 hash of the password (64 hex characters)
     * @note Use this when you want to store pre-computed password hashes
     */
    void addBasicAuthUserHashed(const std::string& username, const std::string& hashedPassword);
    
    /**
     * @brief Generate SHA-256 hash from a plain text password
     * @param password Plain text password
     * @return SHA-256 hash as hexadecimal string (64 characters)
     * @note Useful for generating hashes to store in configuration files
     */
    static std::string hashPassword(const std::string& password);
    
    /**
     * @brief Remove a user from Basic Authentication
     * @param username The username to remove
     * @return true if user was removed, false if not found
     */
    bool removeBasicAuthUser(const std::string& username);
    
    /**
     * @brief Add a page to the protected pages list (requires authentication)
     * @param path The path to protect (e.g., "/admin", "/api/admin")
     * @note Page will only be protected if authentication is enabled and users exist
     */
    void addProtectedPage(const std::string& path);
    
    /**
     * @brief Remove a page from protected pages list
     * @param path The path to unprotect
     * @return true if page was removed, false if not found
     */
    bool removeProtectedPage(const std::string& path);
    
    /**
     * @brief Clear all Basic Authentication users
     */
    void clearBasicAuthUsers();
    
    /**
     * @brief Clear all protected pages
     */
    void clearProtectedPages();

    // ========== Page Gate Methods ==========

    /**
     * @brief Register a custom access check for a static HTML page (sync or async gate).
     * @param path Page path to gate (supports asterisk wildcard, e.g. /admin/...)
     * @param gate Handler returning true to allow access, false to deny
     * @param redirectTo Redirect target on denial (empty = 404, the same answer as a missing page)
     * @note On the same path, an async gate wins over a sync gate.
     */
    void addGatedPage(const std::string& path, PageGateHandler gate, const std::string& redirectTo = "");
    void addGatedPage(const std::string& path, AsyncPageGateHandler gate, const std::string& redirectTo = "");

    /**
     * @brief Remove a page gate
     * @param path The gated path pattern to remove
     * @return true if a gate was removed
     */
    bool removeGatedPage(const std::string& path);

    /**
     * @brief Clear all page gates
     */
    void clearGatedPages();

    // ========== Route Gate Methods ==========

    /**
     * @brief Remove a route gate (the route handler remains registered)
     * @param path The gated path pattern to remove
     * @return true if a gate was removed
     */
    bool removeGatedRoute(const std::string& path);

    /**
     * @brief Clear all route gates (route handlers remain registered)
     */
    void clearGatedRoutes();

    /**
     * @brief Enable path-scoped CORS with an origin allowlist and OPTIONS preflight.
     * @param options Allowed origins (or "*" for any) and path patterns (e.g. "/v1/...").
     * @note Must be called before init() or start().
     */
    void enableCors(const CorsOptions& options);

    // ========== Email Configuration Methods ==========
#if GERUEST_HAS_CURL && GERUEST_ENABLE_EMAIL
    /**
     * @brief Initialize the email sender with SMTP configuration
     * @param smtpServer SMTP server hostname (e.g., "smtp.gmail.com")
     * @param smtpPort SMTP port (default: 587 for TLS)
     * @param username SMTP username
     * @param password SMTP password (for Gmail, use app-specific password)
     * @param fromAddress Email address to send from
     * @param useTLS Enable TLS encryption (default: true)
     * @note Must be called before using email functionality
     */
    void initEmail(const std::string& smtpServer, int smtpPort,
                   const std::string& username, const std::string& password,
                   const std::string& fromAddress, bool useTLS = true);

    /**
     * @brief Set minimum time interval between emails from same IP
     * @param seconds Minimum seconds between emails (default: 60)
     */
    void setEmailMinInterval(int seconds);

    /**
     * @brief Set maximum number of emails per IP in tracking window
     * @param count Maximum emails allowed (default: 10)
     */
    void setEmailMaxPerIP(size_t count);

    /**
     * @brief Set how long to track IP activity for spam protection
     * @param seconds Seconds to track IP (default: 3600 = 1 hour)
     */
    void setEmailTrackingDuration(int seconds);

    /**
     * @brief Set maximum email queue size
     * @param size Maximum pending emails (default: 1000)
     */
    void setEmailMaxQueueSize(size_t size);

    /**
     * @brief Access the email sender after initEmail() (nullptr if not initialized).
     */
    EmailSender* emailSender();
    const EmailSender* emailSender() const;
#endif  // GERUEST_HAS_CURL && GERUEST_ENABLE_EMAIL

    // ========== Logging Configuration Methods ==========

    /**
     * @brief Redirect log output to a custom sink (default: stdout/stderr).
     * @param sink Called as sink(level, message, context) when shouldLog(level).
     */
    void setLogSink(LogSink sink);

    /** @brief Restore default stdout/stderr logging. */
    void clearLogSink();

    /**
     * @brief Set the log level for filtering log output
     * @param level LogLevel enum value (None, Error, Warning, Info, Debug)
     * @note Default is Error. Set before init() or during runtime
     * 
     * Levels:
     * - None: No logging
     * - Error: Only critical errors (default)
     * - Warning: Errors and warnings (recommended for production)
     * - Info: Errors, warnings, and informational messages
     * - Debug: All messages including verbose debug information
     */
    void setLogLevel(LogLevel level);

    /**
     * @brief Get the current log level
     * @return Current LogLevel
     */
    LogLevel getLogLevel() const;

    /**
     * @brief Initializes the listen socket and binds to the configured address/port.
     * @return true on success, false if bind address resolution or listen failed (error is logged).
     * @note Call before start(). On failure the acceptor is left closed; fix config before retrying.
     */
    bool init();

    void start();

    void stop();

    /**
     * @brief Checks if the server is currently running.
     * @return true if the server is running, false otherwise.
     */
    bool isRunning();

    /**
     * @brief TCP port the listen socket is bound to (valid after init()).
     * @return Port in host byte order, or -1 if init() has not succeeded / socket is invalid.
     * @note When setPort(0) was used, this returns the OS-assigned ephemeral port.
     */
    int getListenPort() const;

    /**
     * @brief Activate the /status metrics endpoint (token-protected).
     *
     * The endpoint returns a JSON snapshot of server health and metrics
     * (health + reasons, requests, errors, queue, io, websocket, latency, process, system).
     * Access requires `Authorization: Bearer <token>` (or `?token=`).
     * In dev mode, the token check is skipped and the endpoint is openly accessible.
     *
     * Also registers `GET /status/errors?last=<n>`: the newest n (default 100) logged errors (4xx/5xx,
     * rejected requests, handler exceptions), persisted with the metrics. See setErrorLogCapacity().
     *
     * Every field and the health rules are documented in doc/STATUS.md.
     *
     * @param token Bearer token required in the Authorization header.
     * @note Should be called before start().
     */
    void enableStatus(const std::string& token);

    /**
     * @brief Override path for persisted /status metrics (JSON). Default: geruest-status-state.json in cwd.
     * @note Call before start().
     */
    void setStatusPersistencePath(std::string path);

    const std::string& getStatusPersistencePath() const { return _statusPersistencePath; }

    /**
     * @brief Max entries kept in the /status/errors log (default 1000, max 1'000'000, 0 = disabled).
     * Larger values are clamped. Shrinking drops the oldest entries.
     * @note Call before start(); can also be set with ERROR_LOG_CAPACITY in .env.
     */
    void setErrorLogCapacity(size_t capacity);

   private:
    boost::asio::io_context                         io_ctx_;
    std::optional<boost::asio::ip::tcp::acceptor> acceptor_;
    std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> work_guard_;
    std::optional<boost::asio::steady_timer> _acceptRetryTimer;

    std::atomic<size_t> _activeSessions{0};

    std::atomic<bool> running{false};

    int port = 8080;

    std::string hostname_ = "localhost";
    std::string bindAddress_ = "0.0.0.0";

    bool _statusActive = false;
    std::string _statusToken;

    std::string _statusPersistencePath{"geruest-status-state.json"};
    std::thread _statusPersistenceThread;

    ServerData serverData;

#if GERUEST_HAS_CURL && GERUEST_ENABLE_EMAIL
    std::unique_ptr<EmailSender> _emailSender;
#endif

    // Thread pool configuration
    size_t _workerThreadCount = std::thread::hardware_concurrency() * 2;
    size_t _maxQueueSize = 500;
    DatabaseBackend _databaseBackend = DatabaseBackend::None;
    db::CommonConfig _dbCommonConfig;
#if GERUEST_HAS_LIBPQ
    db::PostgresConfig _postgresConfig;
#endif
#if GERUEST_HAS_SQLITE
    db::SqliteConfig _sqliteConfig;
#endif

    // Configuration flags to track values set explicitly via code
    // Values set via code take precedence over .env and environment variables
    struct ConfigFlags {
        bool portSet = false;
        bool hostnameSet = false;
        bool bindAddressSet = false;
        bool webpConversionSet = false;
        bool webpQualitySet = false;
        bool devModeSet = false;
        bool mergeAssetsSet = false;
        bool workerThreadsSet = false;
        bool maxQueueSizeSet = false;
        bool maxConnectionsPerIPSet = false;
        bool connectionLimitExemptIPsSet = false;
        bool maxRequestsPerConnectionSet = false;
        bool httpIdleTimeoutSet = false;
        bool httpRequestTimeoutSet = false;
        bool httpWriteTimeoutSet = false;
        bool webSocketAllowedOriginsSet = false;
        bool errorLogCapacitySet = false;
        bool textResponseCacheMaxEntryBytesSet = false;
        bool textResponseCacheMaxTotalBytesSet = false;
        bool staticCacheMaxAgeSet = false;
        bool staticHtmlCacheMaxAgeSet = false;
        bool cacheBustTokenSet = false;
        bool logLevelSet = false;
        bool databaseBackendSet = false;
        bool databasePoolSizeSet = false;
        bool sqliteExecutorThreadsSet = false;
#if GERUEST_HAS_LIBPQ
        bool postgresConfigSet = false;
#endif
#if GERUEST_HAS_SQLITE
        bool sqliteConfigSet = false;
#endif
        
#if GERUEST_HAS_CURL && GERUEST_ENABLE_EMAIL
        // Email configuration flags
        bool emailInitialized = false;
        bool emailMinIntervalSet = false;
        bool emailMaxPerIPSet = false;
        bool emailTrackingDurationSet = false;
        bool emailMaxQueueSizeSet = false;
#endif
    } _configFlags;

    // Thread pool: each thread runs io_ctx_.run()
    std::vector<std::thread> _workerThreads;
    std::atomic<bool> _workersRunning{false};

    void sendToLogger(const std::string& message) const;

    void sendToLoggerError(const std::string& message) const;

    void doAccept();
    void scheduleAcceptRetry(std::chrono::milliseconds delay);

    void releaseSessionSlot(const std::string& clientIp);

    IpConnectionLimiter _ipLimiter;

    /**
     * @brief Starts io_context worker threads and posts the accept loop.
     */
    void startWorkers();

    /**
     * @brief Stops acceptor and io_context and joins worker threads.
     */
    void stopWorkers();

    void statusPersistenceLoop();

    /** Called once per second: queue fill sample and cgroup CPU usage sample (see Status.cpp). */
    void sampleStatusGauges();

    /** 503 when inactive, 401 on a bad token, nullopt when the caller may proceed. */
    std::optional<HTTPResponse> checkStatusAccess(const HTTPRequest& req) const;
    HTTPResponse handleStatusRequest(const HTTPRequest& req) const;
    HTTPResponse handleStatusErrorsRequest(const HTTPRequest& req) const;

    void workerRunLoop();
    void initializeDatabaseFromConfig();
};

}  // namespace geruest

#endif  // GERUEST_GERUEST_HPP
