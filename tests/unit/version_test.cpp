// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// include/microtel/version.hpp spells the release twice: as kVersionString and
// as kVersionMajor/Minor/Patch. version-drift-check.sh compares both against
// PROJECT_VERSION, but nothing compiled checked the two against each other, so
// a hand edit could leave the public API reporting two different versions.
// It also holds the README, CONTRIBUTING.md, SECURITY.md, the benchmark snapshot
// docs, the FetchContent/CPM consumer projects and the project site's install
// snippet to the same version.

#include "microtel/version.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace
{

TEST(VersionTest, ComponentsSpellTheVersionString)
{
    const std::string composed = std::to_string(microtel::kVersionMajor) + "." +
                                 std::to_string(microtel::kVersionMinor) + "." +
                                 std::to_string(microtel::kVersionPatch);
    EXPECT_EQ(composed, microtel::kVersionString);
}

/// The whole of a file in the source tree, or empty if it cannot be read.
std::string ReadSourceFile(const char* path)
{
    const std::ifstream in{path};
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

// docs/releasing.md §1: the README and CONTRIBUTING.md name the release in prose
// that version-drift-check.sh does not read, so a release could ship telling
// readers to clone the previous tag.
TEST(VersionTest, ReadmeNamesTheCurrentRelease)
{
    const std::string readme = ReadSourceFile(MICROTEL_README_PATH);
    ASSERT_FALSE(readme.empty()) << "cannot read " << MICROTEL_README_PATH;
    const std::string version{microtel::kVersionString};
    EXPECT_NE(readme.find("The current release is **v" + version + "**"), std::string::npos)
        << "README Status section does not name v" << version;
    EXPECT_NE(readme.find("git clone --branch v" + version + " "), std::string::npos)
        << "README Getting started does not clone v" << version;
    EXPECT_NE(readme.find("GIT_TAG        v" + version + "\n"), std::string::npos)
        << "README Install FetchContent snippet does not pin v" << version;
    EXPECT_NE(readme.find("\"gh:microtel-org/microtel@" + version + "\""), std::string::npos)
        << "README Install CPM snippet does not pin " << version;
}

TEST(VersionTest, ContributingNamesTheCurrentRelease)
{
    const std::string contributing = ReadSourceFile(MICROTEL_CONTRIBUTING_PATH);
    ASSERT_FALSE(contributing.empty()) << "cannot read " << MICROTEL_CONTRIBUTING_PATH;
    EXPECT_NE(
        contributing.find("The current release is v" + std::string{microtel::kVersionString} + "."),
        std::string::npos)
        << "CONTRIBUTING.md does not name v" << microtel::kVersionString;
}

// docs/releasing.md §3: SECURITY.md's supported-versions table marks the current
// release, and nothing else checks that it was moved forward.
TEST(VersionTest, SecurityPolicyNamesTheCurrentRelease)
{
    const std::string security = ReadSourceFile(MICROTEL_SECURITY_PATH);
    ASSERT_FALSE(security.empty()) << "cannot read " << MICROTEL_SECURITY_PATH;
    EXPECT_NE(security.find("current release (" + std::string{microtel::kVersionString} + ")"),
              std::string::npos)
        << "SECURITY.md does not mark " << microtel::kVersionString << " as the current release";
}

// docs/releasing.md §3: only the latest minor of the latest major is supported,
// so a bump that adds the new row must also demote the old one. Marking the new
// release current (above) does not catch a forgotten demotion.
TEST(VersionTest, SecurityPolicySupportsOnlyTheCurrentMinor)
{
    const std::string security = ReadSourceFile(MICROTEL_SECURITY_PATH);
    ASSERT_FALSE(security.empty()) << "cannot read " << MICROTEL_SECURITY_PATH;
    const std::string current_row = "| " + std::to_string(microtel::kVersionMajor) + "." +
                                    std::to_string(microtel::kVersionMinor) + ".x |";
    constexpr std::string_view kSupportedMark = "✅";  // the table's "supported" tick

    std::istringstream lines{security};
    std::string line;
    std::vector<std::string> supported_rows;
    while (std::getline(lines, line))
    {
        if (line.starts_with("| ") && line.find(kSupportedMark) != std::string::npos)
        {
            supported_rows.push_back(line);
        }
    }
    ASSERT_EQ(supported_rows.size(), 1U) << "SECURITY.md marks more than one version supported";
    EXPECT_TRUE(supported_rows.front().starts_with(current_row))
        << "the supported row is not " << current_row << ": " << supported_rows.front();
}

// docs/releasing.md §5: each published benchmark snapshot is either refreshed
// for the release or says which release it was not re-measured for. Either way
// it names the release, so a snapshot nobody looked at fails here.
TEST(VersionTest, BenchSnapshotAccountsForTheCurrentRelease)
{
    const std::string version = "v" + std::string{microtel::kVersionString};
    for (const char* const doc : {"/README.md", "/leaf-footprint.md", "/sizes/library-sizes.md"})
    {
        const std::string path = std::string{MICROTEL_BENCH_RESULTS_DIR} + doc;
        const std::string text = ReadSourceFile(path.c_str());
        ASSERT_FALSE(text.empty()) << "cannot read " << path;
        EXPECT_NE(text.find(version), std::string::npos)
            << path << " neither describes a " << version << " run nor says it was not re-measured";
    }
}

// docs/releasing.md §1: tests/consumer_fetchcontent and tests/consumer_cpm pin the
// release tag an application would fetch, mirroring the README's Install
// snippets. CI overrides both pins with the checkout under test, so a stale pin
// never fails CI — which is exactly why nothing caught one. Run without the
// override, a stale pin builds the previous release, and main.cpp's version
// check then compares that release against itself and still passes.
TEST(VersionTest, ConsumerProjectsPinTheCurrentRelease)
{
    const std::string version{microtel::kVersionString};

    const std::string fetchcontent = ReadSourceFile(MICROTEL_CONSUMER_FETCHCONTENT_PATH);
    ASSERT_FALSE(fetchcontent.empty()) << "cannot read " << MICROTEL_CONSUMER_FETCHCONTENT_PATH;
    EXPECT_NE(fetchcontent.find("GIT_TAG        v" + version + "\n"), std::string::npos)
        << "tests/consumer_fetchcontent does not pin v" << version;

    const std::string cpm = ReadSourceFile(MICROTEL_CONSUMER_CPM_PATH);
    ASSERT_FALSE(cpm.empty()) << "cannot read " << MICROTEL_CONSUMER_CPM_PATH;
    EXPECT_NE(cpm.find("\"gh:microtel-org/microtel@" + version + "\""), std::string::npos)
        << "tests/consumer_cpm does not pin " << version;
}

// docs/releasing.md §1: the project site's FetchContent snippet is the one a
// visitor copies. v1.3.0 shipped with it still pinning v1.2.6, because nothing
// held it to the release the way the README's snippets are held above.
TEST(VersionTest, SiteInstallSnippetPinsTheCurrentRelease)
{
    const std::string site = ReadSourceFile(MICROTEL_SITE_PATH);
    ASSERT_FALSE(site.empty()) << "cannot read " << MICROTEL_SITE_PATH;
    const std::string version{microtel::kVersionString};
    EXPECT_NE(site.find("GIT_TAG        v" + version + ")"), std::string::npos)
        << "site/index.html FetchContent snippet does not pin v" << version;
}

/// @p text lower-cased, for case-insensitive searches of prose.
std::string Lowered(std::string text)
{
    std::ranges::transform(
        text, text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// docs/releasing.md §5 (landing page, part 3): nanopb left the leaf in v1.4.0
// (ICP 0051), and the site went on quoting its flash figure in copy and in
// both images. The site and the social card's source must not name it.
TEST(VersionTest, SiteNamesNoRetiredLeafEncoder)
{
    for (const char* const path : {MICROTEL_SITE_PATH, MICROTEL_SITE_OG_SOURCE_PATH})
    {
        const std::string text = ReadSourceFile(path);
        ASSERT_FALSE(text.empty()) << "cannot read " << path;
        EXPECT_EQ(Lowered(text).find("nanopb"), std::string::npos) << path << " still names nanopb";
    }
}

/// The leaf flash figure ("6.5 KB") on the social card's source, or empty.
std::string SocialCardFigure()
{
    const std::string card = ReadSourceFile(MICROTEL_SITE_OG_SOURCE_PATH);
    constexpr std::string_view kFigureEnd = " KB</text>";
    const std::size_t end = card.find(kFigureEnd);
    if (end == std::string::npos)
    {
        return {};
    }
    const std::size_t start = card.rfind('>', end);
    if (start == std::string::npos)
    {
        return {};
    }
    return card.substr(start + 1, end - start - 1) + " KB";
}

// docs/releasing.md §5 (landing page, part 4): og.png is rendered from og.html,
// and the page's og:image:alt text describes it in words. Both name the leaf's
// flash figure; they must name the same one.
TEST(VersionTest, SocialCardAltTextMatchesItsSource)
{
    const std::string figure = SocialCardFigure();
    ASSERT_FALSE(figure.empty()) << MICROTEL_SITE_OG_SOURCE_PATH << " has no \"<n> KB\" figure";

    const std::string site = ReadSourceFile(MICROTEL_SITE_PATH);
    ASSERT_FALSE(site.empty()) << "cannot read " << MICROTEL_SITE_PATH;
    EXPECT_NE(site.find("og:image:alt\" content=\"microtel: " + figure + " flash"),
              std::string::npos)
        << "site/index.html's og:image:alt does not name the card's figure, " << figure;
}

// docs/releasing.md §5 (landing page, part 2): the page rounds the leaf's flash
// to "~N KB" in the stats strip and the leaf section. v1.3.0 and v1.4.0 both
// came close to shipping one of them stale; every one must be the card's.
TEST(VersionTest, SiteLeafFlashFiguresMatchTheSocialCard)
{
    const std::string figure = SocialCardFigure();
    ASSERT_FALSE(figure.empty()) << MICROTEL_SITE_OG_SOURCE_PATH << " has no \"<n> KB\" figure";
    const std::string site = ReadSourceFile(MICROTEL_SITE_PATH);
    ASSERT_FALSE(site.empty()) << "cannot read " << MICROTEL_SITE_PATH;

    constexpr std::string_view kUnit = " KB";
    int seen = 0;
    for (std::size_t at = site.find('~'); at != std::string::npos; at = site.find('~', at + 1))
    {
        const std::size_t unit = site.find(kUnit, at);
        const std::string number =
            site.substr(at + 1, unit == std::string::npos ? 0 : unit - at - 1);
        if (number.empty() || number.find_first_not_of("0123456789.") != std::string::npos)
        {
            continue;  // a "~" that does not start "~<number> KB"
        }
        ++seen;
        EXPECT_EQ(number + std::string{kUnit}, figure)
            << "site/index.html says ~" << number << " KB";
    }
    EXPECT_GT(seen, 0) << "site/index.html has no \"~<n> KB\" leaf figure";
}

// docs/releasing.md §5 (landing page, part 1): the Endpoints list says OTLP/gRPC
// is grpc://…:4317. An http:// URL to 4317 speaks OTLP/HTTP unless the protocol
// is also set, so a sample that uses one contradicts the list beside it.
TEST(VersionTest, SiteGrpcEndpointsUseTheGrpcScheme)
{
    const std::string site = ReadSourceFile(MICROTEL_SITE_PATH);
    ASSERT_FALSE(site.empty()) << "cannot read " << MICROTEL_SITE_PATH;
    constexpr std::string_view kScheme = "http://";
    for (std::size_t at = site.find(kScheme); at != std::string::npos;
         at = site.find(kScheme, at + 1))
    {
        const std::size_t end = site.find_first_of(" \"'<)", at);
        const std::string url = site.substr(at, end == std::string::npos ? 0 : end - at);
        EXPECT_EQ(url.find(":4317"), std::string::npos)
            << url << " on site/index.html: OTLP/gRPC is grpc://…:4317";
    }
}

}  // namespace
