#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#include "data/HTTPRequest.hpp"
#include "data/ServerData.hpp"
#include "handler/StaticFileResolver.hpp"

using namespace geruest;

namespace {

HTTPRequest makeRequest(const std::string& acceptLanguage = {}) {
    std::string headers = "GET / HTTP/1.1\r\nHost: example.com\r\n";
    if (!acceptLanguage.empty()) {
        headers += "Accept-Language: " + acceptLanguage + "\r\n";
    }
    headers += "\r\n";
    return HTTPRequest(HttpHeadersOnlyTag{}, headers, "127.0.0.1", "/site/root");
}

}  // namespace

TEST(StaticFileResolver, RootPathWithLanguages) {
    ServerData sd;
    sd.setRoot("/site/root");
    sd.setAvailableLanguages({"en", "de"});

    StaticFileResolver resolver(sd);
    std::string path = "/";
    const std::string result = resolver.buildPath(path, StaticFileResolver::getExtension(path), makeRequest("de"));

    EXPECT_EQ(result, "/site/root/html/de/index.html");
}

TEST(StaticFileResolver, AssetsPathDirect) {
    ServerData sd;
    sd.setRoot("/site/root");

    StaticFileResolver resolver(sd);
    std::string path = "/assets/images/foo.png";
    const std::string result = resolver.buildPath(path, StaticFileResolver::getExtension(path), makeRequest());

    EXPECT_EQ(result, "/site/root/assets/images/foo.png");
}

TEST(StaticFileResolver, BlocksPathTraversal) {
    ServerData sd;
    sd.setRoot("/site/root");

    StaticFileResolver resolver(sd);
    std::string path = "/../../etc/passwd";
    const std::string result = resolver.buildPath(path, StaticFileResolver::getExtension(path), makeRequest());

    EXPECT_TRUE(result.empty());
}

TEST(StaticFileResolver, UnknownExtensionReturnsEmpty) {
    ServerData sd;
    sd.setRoot("/site/root");

    StaticFileResolver resolver(sd);
    std::string path = "/file.unknownext";
    const std::string result = resolver.buildPath(path, StaticFileResolver::getExtension(path), makeRequest());

    EXPECT_TRUE(result.empty());
}

TEST(StaticFileResolver, GetExtensionDefaultsToHtml) {
    EXPECT_EQ(StaticFileResolver::getExtension("/page"), "html");
    EXPECT_EQ(StaticFileResolver::getExtension("/page.html"), "html");
}

TEST(StaticFileResolver, GetContentTypeKnownExtension) {
    EXPECT_EQ(StaticFileResolver::getContentType("css"), "text/css");
    EXPECT_EQ(StaticFileResolver::getContentType("unknown"), "application/octet-stream");
}

TEST(StaticFileResolver, ImageResolutionKeepsSubfolder) {
    const auto root = std::filesystem::temp_directory_path() / "geruest_resolver_images";
    std::filesystem::create_directories(root / "assets/images/shots");
    std::ofstream(root / "assets/images/shots/view.png") << "x";
    std::ofstream(root / "assets/images/logo.png") << "x";

    ServerData sd;
    sd.setRoot(root.string());
    sd.setAvailableLanguages({"en", "de"});
    StaticFileResolver resolver(sd);

    const auto resolve = [&](std::string path) {
        return resolver.buildPath(path, StaticFileResolver::getExtension(path), makeRequest());
    };
    const std::string images = root.string() + "/assets/images";

    EXPECT_EQ(resolve("/shots/view.png"), images + "/shots/view.png");
    EXPECT_EQ(resolve("/shots/view.webp"), images + "/shots/view.webp");
    EXPECT_EQ(resolve("/de/projects/shots/view.png"), images + "/shots/view.png");
    EXPECT_EQ(resolve("/projects/logo.png"), images + "/logo.png");
    EXPECT_EQ(resolve("/shots/missing.png"), images + "/missing.png");

    std::filesystem::remove_all(root);
}

TEST(StaticFileResolver, ImageResolutionIgnoresRequestHeaders) {
    const auto root = std::filesystem::temp_directory_path() / "geruest_resolver_headers";
    std::filesystem::create_directories(root / "assets/images/shots");
    std::ofstream(root / "assets/images/shots/view.png") << "x";
    std::ofstream(root / "assets/images/view.png") << "x";

    ServerData sd;
    sd.setRoot(root.string());
    StaticFileResolver resolver(sd);

    const HTTPRequest request(HttpHeadersOnlyTag{},
                              "GET / HTTP/1.1\r\nHost: example.com\r\n"
                              "Referer: http://example.com/shots/page\r\nX-Forwarded-Proto: https\r\n\r\n",
                              "127.0.0.1", root.string());
    std::string path = "/shots/view.png";

    EXPECT_EQ(resolver.buildPath(path, "png", request), root.string() + "/assets/images/shots/view.png");

    std::filesystem::remove_all(root);
}

TEST(StaticFileResolver, AccessPathsNameTheFileThatIsServed) {
    ServerData sd;
    sd.setRoot("/site/root");
    sd.setAvailableLanguages({"en", "de"});
    BasicAuth& auth = sd.getBasicAuth();
    auth.setEnabled(true);
    auth.addUser("user", "pw");
    auth.addProtectedPage("/admin.html");
    auth.addProtectedPage("/");
    auth.addProtectedPage("/report.pdf");
    auth.addProtectedPage("/photo.png");
    StaticFileResolver resolver(sd);

    const auto isProtected = [&](const std::string& request, const std::string& file) {
        return sd.requiresBasicAuth(resolver.accessPaths(request, "/site/root" + file));
    };

    EXPECT_TRUE(isProtected("/admin/", "/html/en/admin/.html"));
    EXPECT_TRUE(isProtected("/de/admin", "/html/de/admin.html"));
    EXPECT_TRUE(isProtected("/index", "/html/en/index.html"));
    EXPECT_TRUE(isProtected("/de/", "/html/de/index.html"));
    EXPECT_TRUE(isProtected("/report.pdf", "/assets/docs/report.pdf"));
    EXPECT_TRUE(isProtected("/en/report.pdf", "/assets/docs/report.pdf"));
    EXPECT_TRUE(isProtected("/a/photo.png", "/assets/images/photo.png"));
    EXPECT_TRUE(isProtected("/assets/images/photo.webp", "/assets/images/photo.webp"));
    EXPECT_FALSE(isProtected("/public", "/html/en/public.html"));
}

