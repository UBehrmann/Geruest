/**
 * @file ServerData.cpp
 * @brief ServerData facade helpers and merged-asset owner lookup.
 */

#include <cctype>
#include "ServerData.hpp"

#include "SiteRevision.hpp"
#include "modules/ModuleHooks.hpp"

#include <algorithm>
#include <iostream>

namespace geruest {

void ServerData::wireLanguagePointers_() {
    _routes.setLanguageConfig(&_languages);
    _gates.setLanguageConfig(&_languages);
}

ServerData::ServerData() {
    wireLanguagePointers_();
}

ServerData::ServerData(const ServerData& other)
    : _languages(other._languages),
      _routes(other._routes),
      _gates(other._gates),
      _obfuscation(other._obfuscation),
      _root(other._root),
      _removeComments(other._removeComments),
      _mergeAssets(other._mergeAssets),
      _devMode(other._devMode),
      _webpConversion(other._webpConversion),
      _webpQuality(other._webpQuality),
      _maxRequestsPerConnection(other._maxRequestsPerConnection),
      _httpTimeouts(other._httpTimeouts),
      _webSocketAllowedOrigins(other._webSocketAllowedOrigins),
      _textResponseCacheMaxEntryBytes(other._textResponseCacheMaxEntryBytes),
      _textResponseCacheMaxTotalBytes(other._textResponseCacheMaxTotalBytes),
      _staticCacheMaxAge(other._staticCacheMaxAge),
      _staticHtmlCacheMaxAge(other._staticHtmlCacheMaxAge),
      _cacheBustToken(other._cacheBustToken),
      _cacheBustTokenManual(other._cacheBustTokenManual),
      _notFoundPage(other._notFoundPage),
      _corsConfig(other._corsConfig),
      _basicAuth(other._basicAuth),
      _logLevel(other._logLevel.load(std::memory_order_relaxed)),
      _logSink(other._logSink),
      _databaseClient(other._databaseClient) {
    wireLanguagePointers_();
}

ServerData& ServerData::operator=(const ServerData& other) {
    if (this != &other) {
        _languages = other._languages;
        _routes = other._routes;
        _gates = other._gates;
        _obfuscation = other._obfuscation;
        _root = other._root;
        _removeComments = other._removeComments;
        _mergeAssets = other._mergeAssets;
        _devMode = other._devMode;
        _webpConversion = other._webpConversion;
        _webpQuality = other._webpQuality;
        _maxRequestsPerConnection = other._maxRequestsPerConnection;
        _httpTimeouts = other._httpTimeouts;
        _webSocketAllowedOrigins = other._webSocketAllowedOrigins;
        _textResponseCacheMaxEntryBytes = other._textResponseCacheMaxEntryBytes;
        _textResponseCacheMaxTotalBytes = other._textResponseCacheMaxTotalBytes;
        _staticCacheMaxAge = other._staticCacheMaxAge;
        _staticHtmlCacheMaxAge = other._staticHtmlCacheMaxAge;
        _cacheBustToken = other._cacheBustToken;
        _cacheBustTokenManual = other._cacheBustTokenManual;
        _notFoundPage = other._notFoundPage;
        _corsConfig = other._corsConfig;
        _basicAuth = other._basicAuth;
        _logLevel.store(other._logLevel.load(std::memory_order_relaxed), std::memory_order_relaxed);
        _logSink = other._logSink;
        _databaseClient = other._databaseClient;
        wireLanguagePointers_();
    }
    return *this;
}

ServerData::ServerData(const std::unordered_map<std::string, RouteHandler>& routes, std::string root) : _root(std::move(root)) {
    for (const auto& entry : routes) {
        _routes.addRoute(entry.first, entry.second);
    }
    wireLanguagePointers_();
}

std::unordered_map<std::string, RouteHandler> ServerData::getRoutes() {
    return _routes.getRoutesMerged();
}

const std::unordered_map<std::string, RouteHandler>& ServerData::getRoutes() const {
    return _routes.getExactRoutes();
}

void ServerData::addRoute(const std::string& path, RouteHandler routeHandler) {
    _routes.addRoute(path, std::move(routeHandler));
}

void ServerData::addRoute(const std::string& path, AsyncRouteHandler routeHandler) {
    _routes.addRoute(path, std::move(routeHandler));
}

void ServerData::addWebSocketRoute(const std::string& path, WebSocketHandler routeHandler) {
    _routes.addWebSocketRoute(path, std::move(routeHandler));
}

bool ServerData::addRedirect(const std::string& from, const std::string& to, int status) {
    return _routes.addRedirect(from, to, status);
}

size_t ServerData::addRedirects(const std::unordered_map<std::string, std::string>& redirects, int status) {
    return _routes.addRedirects(redirects, status);
}

std::optional<std::pair<std::string, int>> ServerData::findMatchingRedirect(const std::string& path) const {
    return _routes.findMatchingRedirect(path);
}

bool ServerData::addPageGate(const std::string& path, PageGateHandler handler, const std::string& redirectTo) {
    return _gates.addPageGate(path, std::move(handler), redirectTo);
}

bool ServerData::addAsyncPageGate(const std::string& path, AsyncPageGateHandler handler,
                                  const std::string& redirectTo) {
    return _gates.addAsyncPageGate(path, std::move(handler), redirectTo);
}

bool ServerData::removePageGate(const std::string& path) { return _gates.removePageGate(path); }

void ServerData::clearPageGates() { _gates.clearPageGates(); }

std::optional<PageGateRule> ServerData::findMatchingPageGate(const std::string& path) const {
    return _gates.findMatchingPageGate(path);
}

std::optional<AsyncPageGateRule> ServerData::findMatchingAsyncPageGate(const std::string& path) const {
    return _gates.findMatchingAsyncPageGate(path);
}

std::optional<ResolvedPageGate> ServerData::findResolvedPageGate(const std::string& path) const {
    return _gates.findResolvedPageGate(path);
}

std::vector<std::string> ServerData::pageAliases(const std::string& path) const {
    const auto& languages = getAvailableLanguages();
    const auto isLetter = [](char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; };

    std::vector<std::string> aliases{canonicalRequestPath(path)};
    // Without configured languages, HtmlBuilder treats any two letters as a language.
    while (true) {
        const std::string& last = aliases.back();
        if (last.size() < 3 || last[0] != '/' || !isLetter(last[1]) || !isLetter(last[2]) ||
            (last.size() > 3 && last[3] != '/') ||
            (!languages.empty() &&
             std::find(languages.begin(), languages.end(), last.substr(1, 2)) == languages.end())) {
            break;
        }
        std::string stripped = last.size() == 3 ? "/" : last.substr(3);
        aliases.push_back(std::move(stripped));
    }

    const size_t count = aliases.size();
    for (size_t i = 0; i < count; ++i) {
        const std::string alias = aliases[i];
        if (alias == "/") {
            aliases.emplace_back("/index");
        } else if (alias == "/index") {
            aliases.emplace_back("/");
        } else if (alias.size() == 9 && alias.compare(3, 6, "/index") == 0) {
            aliases.push_back(alias.substr(0, 3));
        }
    }
    return aliases;
}

bool ServerData::requiresBasicAuth(const std::vector<std::string>& paths) const {
    return std::any_of(paths.begin(), paths.end(),
                       [this](const std::string& path) { return _basicAuth.requiresAuth(path); });
}

std::string ServerData::resolvePageGateRedirect(const std::string& redirectTo,
                                                const std::string& requestPath) const {
    return _gates.resolvePageGateRedirect(redirectTo, requestPath);
}

bool ServerData::addRouteGate(const std::string& path, RouteGateHandler handler) {
    return _gates.addRouteGate(path, std::move(handler));
}

bool ServerData::addAsyncRouteGate(const std::string& path, AsyncRouteGateHandler handler) {
    return _gates.addAsyncRouteGate(path, std::move(handler));
}

bool ServerData::removeRouteGate(const std::string& path) { return _gates.removeRouteGate(path); }

void ServerData::clearRouteGates() { _gates.clearRouteGates(); }

std::optional<RouteGateRule> ServerData::findMatchingRouteGate(const std::string& path) const {
    return _gates.findMatchingRouteGate(path);
}

std::optional<ResolvedRouteGate> ServerData::findResolvedRouteGate(const std::string& path) const {
    return _gates.findResolvedRouteGate(path);
}

std::optional<RouteHandler> ServerData::findMatchingRoute(const std::string& path) const {
    return _routes.findMatchingRoute(path);
}

std::optional<AsyncRouteHandler> ServerData::findMatchingAsyncRoute(const std::string& path) const {
    return _routes.findMatchingAsyncRoute(path);
}

std::optional<WebSocketHandler> ServerData::findMatchingWebSocketRoute(const std::string& path) const {
    return _routes.findMatchingWebSocketRoute(path);
}

void ServerData::setWebSocketMaxMessageBytes(size_t bytes) { _routes.setWebSocketMaxMessageBytes(bytes); }

void ServerData::setWebSocketMaxFrameBytes(size_t bytes) { _routes.setWebSocketMaxFrameBytes(bytes); }

void ServerData::setWebSocketIdleTimeout(std::chrono::seconds seconds) {
    _routes.setWebSocketIdleTimeout(seconds);
}

void ServerData::setWebSocketPingInterval(std::chrono::seconds seconds) {
    _routes.setWebSocketPingInterval(seconds);
}

void ServerData::addWebSocketSubprotocol(std::string name) { _routes.addWebSocketSubprotocol(std::move(name)); }

const WebSocketLimits& ServerData::getWebSocketLimits() const { return _routes.getWebSocketLimits(); }

const std::vector<std::string>& ServerData::getWebSocketSubprotocols() const {
    return _routes.getWebSocketSubprotocols();
}

void ServerData::setAvailableLanguages(const std::vector<std::string>& languages) {
    _languages.setAvailableLanguages(languages);
}

const std::vector<std::string>& ServerData::getAvailableLanguages() const {
    return _languages.getAvailableLanguages();
}

const std::string& ServerData::getDefaultLanguage() const { return _languages.getDefaultLanguage(); }

bool ServerData::isLanguageAvailable(const std::string& lang) const { return _languages.isLanguageAvailable(lang); }

bool ServerData::hasLanguages() const { return _languages.hasLanguages(); }

std::optional<std::string> ServerData::languagePrefixFromPath(const std::string& path) const {
    return _languages.languagePrefixFromPath(path);
}

std::string ServerData::resolvePreferredLanguage(std::string_view acceptLanguage) const {
    return _languages.resolvePreferredLanguage(acceptLanguage);
}

std::string ServerData::localizePathWithRequestLanguage(const std::string& path,
                                                        const std::string& requestPath) const {
    return _languages.localizePathWithRequestLanguage(path, requestPath);
}

void ServerData::setLogLevel(LogLevel level) { _logLevel.store(level, std::memory_order_relaxed); }

LogLevel ServerData::getLogLevel() const { return _logLevel.load(std::memory_order_relaxed); }

bool ServerData::shouldLog(LogLevel level) const {
    return static_cast<int>(level) <= static_cast<int>(_logLevel.load(std::memory_order_relaxed));
}

void ServerData::setLogSink(LogSink sink) { _logSink = std::move(sink); }

void ServerData::clearLogSink() { _logSink = nullptr; }

void ServerData::emitLog(LogLevel level, std::string_view message, std::string_view context) const {
    if (!shouldLog(level)) {
        return;
    }
    if (_logSink) {
        _logSink(level, message, context);
        return;
    }
    if (level <= LogLevel::Error) {
        if (context.empty()) {
            std::cerr << "Error: " << message << std::endl;
        } else {
            std::cerr << "Error: " << message << " from " << context << std::endl;
        }
        return;
    }
    if (context.empty()) {
        std::cout << message << std::endl;
    } else {
        std::cout << message << " from " << context << std::endl;
    }
}

void ServerData::setDatabaseClient(std::shared_ptr<db::DatabaseClient> client) {
    _databaseClient = std::move(client);
}

std::shared_ptr<db::DatabaseClient> ServerData::getDatabaseClient() const { return _databaseClient; }

void ServerData::setObfuscationLevel(unsigned int level) { _obfuscation.setLevel(level); }

unsigned int ServerData::getObfuscationLevel() const { return _obfuscation.getLevel(); }

void ServerData::setObfuscationCacheExpiry(int days) { _obfuscation.setCacheExpiryDays(days); }

int ServerData::getObfuscationCacheExpiry() const { return _obfuscation.getCacheExpiryDays(); }

void ServerData::addObfuscationExclusion(const std::string& filename) { _obfuscation.addExclusion(filename); }

bool ServerData::isObfuscationExcluded(const std::string& filename) const { return _obfuscation.isExcluded(filename); }

const std::vector<std::string>& ServerData::getObfuscationExclusions() const { return _obfuscation.getExclusions(); }

void ServerData::addObfuscationPreserveIdent(const std::string& name) { _obfuscation.addPreserveIdent(name); }

void ServerData::addObfuscationExternGlobal(const std::string& name) { _obfuscation.addExternGlobal(name); }

const std::unordered_set<std::string>& ServerData::getObfuscationPreserveIdents() const {
    return _obfuscation.getPreserveIdents();
}

const std::unordered_set<std::string>& ServerData::getObfuscationExternGlobals() const {
    return _obfuscation.getExternGlobals();
}

void ServerData::loadObfuscationExternsFromText(const std::string& text) {
    _obfuscation.loadExternsFromText(text);
}

void ServerData::setObfuscationStrictUndefined(bool v) { _obfuscation.setStrictUndefined(v); }

bool ServerData::getObfuscationStrictUndefined() const { return _obfuscation.getStrictUndefined(); }

void ServerData::setObfuscationEmitGlobalThisAssignments(bool v) { _obfuscation.setEmitGlobalThisBracket(v); }

bool ServerData::getObfuscationEmitGlobalThisAssignments() const { return _obfuscation.getEmitGlobalThisBracket(); }

void ServerData::setObfuscationValidateWithAcorn(bool v) { _obfuscation.setValidateWithAcorn(v); }

bool ServerData::getObfuscationValidateWithAcorn() const { return _obfuscation.getValidateWithAcorn(); }

void ServerData::setObfuscationAutoBracketKeys(bool v) { _obfuscation.setAutoBracketKeys(v); }

bool ServerData::getObfuscationAutoBracketKeys() const { return _obfuscation.getAutoBracketKeys(); }

bool ServerData::shouldObfuscate() const { return !_devMode && _obfuscation.getLevel() > 0; }

void ServerData::setWebPQuality(float quality) {
    _webpQuality = quality;
    if (_webpQuality < 0.0f) {
        _webpQuality = 0.0f;
    }
    if (_webpQuality > 100.0f) {
        _webpQuality = 100.0f;
    }
}

void ServerData::enableDevMode() {
    _devMode = true;
    setLogLevel(LogLevel::Debug);
    _removeComments = false;
    _textResponseCacheMaxEntryBytes = 0;
    _textResponseCacheMaxTotalBytes = 0;
}

void ServerData::setStaticCacheMaxAge(int seconds) {
    _staticCacheMaxAge = seconds < 0 ? 0 : seconds;
}

void ServerData::setStaticHtmlCacheMaxAge(int seconds) {
    _staticHtmlCacheMaxAge = seconds < 0 ? 0 : seconds;
}

void ServerData::setCacheBustToken(const std::string& token) {
    _cacheBustToken = token;
    _cacheBustTokenManual = true;
}

void ServerData::ensureCacheBustToken() {
    if (_cacheBustTokenManual || !_cacheBustToken.empty()) {
        return;
    }
    _cacheBustToken = computeSiteRevision(_root);
}

bool ServerData::pageRequiresAccessControl(const std::string& pagePath) const {
    const std::string canon = canonicalRequestPath(pagePath);
    return findResolvedPageGate(canon).has_value() || _basicAuth.requiresAuth(canon);
}

void ServerData::setRoot(const std::string& newRoot) {
    _root = newRoot;
    clearMergedAssetOwnerCache_();
}

void ServerData::setMergeAssets(bool value) {
    _mergeAssets = value;
    clearMergedAssetOwnerCache_();
}

void ServerData::clearMergedAssetOwnerCache_() {
    std::lock_guard<std::mutex> lock(_mergedAssetOwnerCacheMutex);
    _mergedAssetOwnerCache.clear();
}

bool ServerData::mightNeedMergedAssetOwnerLookup() const {
    return _mergeAssets && !_root.empty() &&
           (_gates.hasPageGates() || _basicAuth.protectedPageCount() > 0);
}

std::optional<std::string> ServerData::findMergedAssetOwnerPagePath(const std::string& assetRequestPath) const {
    if (!mightNeedMergedAssetOwnerLookup()) {
        return std::nullopt;
    }

    const std::string key = canonicalRequestPath(assetRequestPath);
    {
        std::lock_guard<std::mutex> lock(_mergedAssetOwnerCacheMutex);
        const auto cached = _mergedAssetOwnerCache.find(key);
        if (cached != _mergedAssetOwnerCache.end()) {
            return cached->second;
        }
    }

    const std::optional<std::string> resolved = modules::findMergedAssetOwnerPage(*this, assetRequestPath);
    {
        std::lock_guard<std::mutex> lock(_mergedAssetOwnerCacheMutex);
        _mergedAssetOwnerCache[key] = resolved;
    }
    return resolved;
}

}  // namespace geruest
