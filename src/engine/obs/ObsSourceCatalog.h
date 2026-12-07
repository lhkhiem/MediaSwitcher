#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

enum class ObsCatalogSourceType {
    VideoFile,
    AudioFile,
    ImageFile,
    RtspCamera,
    YouTubeVideo,
    ColorBlank,
};

struct ObsCatalogSource {
    uint64_t id{0};
    ObsCatalogSourceType type{ObsCatalogSourceType::VideoFile};
    std::filesystem::path path;
    std::string endpoint;
    std::string displayName;
    bool systemSource{false};
    bool isLiveStream{false};
    int maxHeight{1080};
    std::string liveStreamUrl;
    std::string fastStreamUrl;
    std::filesystem::path optimizedPath;
};

ObsCatalogSourceType classifyObsLocalFile(const std::filesystem::path& path);
const char* obsCatalogSourceTypeName(ObsCatalogSourceType type);
bool obsCatalogSourceHasTimeline(ObsCatalogSourceType type);
bool obsCatalogSourceHasTimeline(const ObsCatalogSource& source);

class ObsSourceCatalog final {
public:
    uint64_t add(const std::filesystem::path& path);
    uint64_t addRtsp(std::string endpoint, std::string displayName);
    bool updateRtsp(uint64_t id, std::string endpoint, std::string displayName);
    uint64_t addYouTube(std::string endpoint, std::string displayName, int maxHeight = 1080,
                        std::filesystem::path cachedPath = {}, bool isLiveStream = false,
                        std::string liveStreamUrl = {}, std::string fastStreamUrl = {});
    bool updateYouTube(uint64_t id, std::string endpoint, std::string displayName, int maxHeight,
                       std::filesystem::path cachedPath, bool isLiveStream, std::string liveStreamUrl,
                       std::string fastStreamUrl = {});
    bool updateOptimizedPath(uint64_t id, std::filesystem::path optimizedPath);
    uint64_t addSystemBlank(std::string displayName);
    bool relinkLocalFile(uint64_t id, const std::filesystem::path& path);
    bool remove(uint64_t id);
    std::optional<ObsCatalogSource> find(uint64_t id) const;
    const std::vector<ObsCatalogSource>& sources() const { return m_sources; }

private:
    uint64_t replaceFirstBlank(ObsCatalogSourceType type, std::filesystem::path path, std::string endpoint,
                               std::string displayName);
    void reconcileSystemBlanks();

    uint64_t m_nextId{1};
    std::vector<ObsCatalogSource> m_sources;
};
