#include "cache.hpp"
#include "elevation_raster.hpp"

#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>

#include <gdal_priv.h>
#include <ogr_spatialref.h>

namespace {

namespace fs = std::filesystem;
using Dataset = std::unique_ptr<GDALDataset, decltype(&GDALClose)>;

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        auto writable = (fs::temp_directory_path() / "harbor-raster-test.XXXXXX").string();
        if (::mkdtemp(writable.data()) == nullptr) {
            throw std::runtime_error("Cannot create raster fixture directory");
        }
        path_ = writable;
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        fs::remove_all(path_, ignored);
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void requireNear(float value, double expected, double tolerance, const char* message) {
    if (!std::isfinite(value) || std::abs(static_cast<double>(value) - expected) > tolerance) {
        throw std::runtime_error(std::string(message) + " (wanted " + std::to_string(expected) +
                                 ", got " + std::to_string(value) + ")");
    }
}

OGRSpatialReference epsg(int code) {
    OGRSpatialReference srs;
    require(srs.importFromEPSG(code) == OGRERR_NONE, "Cannot construct fixture CRS");
    srs.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    return srs;
}

struct BandMetadata {
    std::optional<double> noData;
    double scale = 1.0;
    double offset = 0.0;
    const char* unit = "m";
};

void writeRaster(const fs::path& path, int width, int height, std::array<double, 6> transform,
                 const OGRSpatialReference* srs, std::span<float> values, BandMetadata metadata = {}) {
    auto* driver = GetGDALDriverManager()->GetDriverByName("GTiff");
    require(driver != nullptr, "GDAL GeoTIFF driver unavailable");
    Dataset dataset(driver->Create(path.c_str(), width, height, 1, GDT_Float32, nullptr), &GDALClose);
    require(dataset != nullptr, "Cannot create fixture raster");
    require(dataset->SetGeoTransform(transform.data()) == CE_None, "Cannot set fixture geotransform");
    if (srs) {
        require(dataset->SetSpatialRef(srs) == CE_None, "Cannot set fixture SRS");
    }
    auto* band = dataset->GetRasterBand(1);
    require(band != nullptr, "Cannot obtain fixture band");
    if (metadata.noData) {
        require(band->SetNoDataValue(*metadata.noData) == CE_None, "Cannot set fixture NoData");
    }
    require(band->SetScale(metadata.scale) == CE_None && band->SetOffset(metadata.offset) == CE_None &&
                band->SetUnitType(metadata.unit) == CE_None,
            "Cannot set fixture band metadata");
    require(values.size() == static_cast<std::size_t>(width) * static_cast<std::size_t>(height),
            "Unexpected fixture dimensions");
    require(band->RasterIO(GF_Write, 0, 0, width, height, values.data(), width, height,
                           GDT_Float32, 0, 0) == CE_None, "Cannot write fixture pixels");
}

void testCoverageAndPriority(const fs::path& directory) {
    const auto srs = epsg(32618);
    constexpr std::array transform{995.0, 10.0, 0.0, 2005.0, 0.0, -10.0};
    constexpr float missing = -32768.0f;
    std::array first{10.0f, 20.0f, 30.0f, 40.0f, missing, 60.0f, 70.0f, 80.0f, 90.0f};
    std::array<float, 9> fallback;
    fallback.fill(123.0f);
    const auto primaryPath = directory / "primary.tif";
    const auto fallbackPath = directory / "fallback.tif";
    writeRaster(primaryPath, 3, 3, transform, &srs, first, {.noData = missing});
    writeRaster(fallbackPath, 3, 3, transform, &srs, fallback);

    const std::array primaryOnly{harbor::ElevationRaster{primaryPath}};
    const auto primary = harbor::sampleElevationRasters(primaryOnly, srs, 1000, -1990, 10, 3, 1);
    require(primary.size() == 3, "Raster result dimensions mismatch");
    requireNear(primary[0], 40.0, 0.001, "Wrong elevation at projected grid node");
    require(std::isnan(primary[1]), "NoData became a usable elevation");
    requireNear(primary[2], 60.0, 0.001, "Wrong projected grid orientation");

    const std::array priority{harbor::ElevationRaster{primaryPath, -2.0},
                              harbor::ElevationRaster{fallbackPath, 7.0}};
    const auto filled = harbor::sampleElevationRasters(priority, srs, 990, -1990, 10, 5, 1);
    require(filled.size() == 5 && std::isnan(filled.front()) && std::isnan(filled.back()),
            "Grid nodes outside source coverage must remain missing");
    requireNear(filled[1], 38.0, 0.001, "Fallback overwrote the first input or its offset");
    requireNear(filled[2], 130.0, 0.001, "Later input did not fill the first input's NoData with its own offset");
    requireNear(filled[3], 58.0, 0.001, "Fallback shifted the sampled elevations");
}

void testInterpolationAndUnits(const fs::path& directory) {
    const auto srs = epsg(32618);
    const auto path = directory / "feet.tif";
    std::array pixels{0.0f, 2.0f, 4.0f, 6.0f};
    writeRaster(path, 2, 2, {995.0, 10.0, 0.0, 2005.0, 0.0, -10.0}, &srs, pixels,
                {.noData = std::nullopt, .scale = 2.0, .offset = 10.0, .unit = "ft"});
    const std::array inputs{harbor::ElevationRaster{path, 3.2}};
    // The point is midway between four centers, with mean raw pixel value 3.
    const auto result = harbor::sampleElevationRasters(inputs, srs, 1005, -1995, 10, 1, 1);
    require(result.size() == 1, "Raster result does not contain one sample");
    requireNear(result.front(), (3.0 * 2.0 + 10.0) * 0.3048 + 3.2, 0.001,
                "Bilinear sampling, band scale and offset, unit conversion, or source offset is wrong");
}

void testGeographicInput(const fs::path& directory) {
    const auto wgs84 = epsg(4326);
    OGRSpatialReference scene;
    require(scene.SetWellKnownGeogCS("WGS84") == OGRERR_NONE &&
                scene.SetAE(40.7, -74.0, 0.0, 0.0) == OGRERR_NONE,
            "Cannot construct local azimuthal projection");
    scene.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);

    const auto path = directory / "geographic.tif";
    std::array pixels{
        12.0f, 14.0f, 16.0f,
        22.0f, 24.0f, 26.0f,
        32.0f, 34.0f, 36.0f,
    };
    writeRaster(path, 3, 3, {-74.003, 0.002, 0.0, 40.703, 0.0, -0.002}, &wgs84, pixels);
    const std::array inputs{harbor::ElevationRaster{path}};
    const auto result = harbor::sampleElevationRasters(inputs, scene, 0, 0, 100, 1, 2);
    require(result.size() == 2, "Geographic raster result dimensions mismatch");
    requireNear(result[0], 24.0, 0.01, "Coordinate transform missed the source raster center");
    require(result[1] > 27.0f && result[1] < 30.0f, "Increasing scene Z must sample to the south");
}

void testMissingCrs(const fs::path& directory) {
    const auto srs = epsg(32618);
    const auto path = directory / "unreferenced.tif";
    std::array pixels{99.0f};
    writeRaster(path, 1, 1, {995.0, 10.0, 0.0, 2005.0, 0.0, -10.0}, nullptr, pixels);
    const std::array inputs{harbor::ElevationRaster{path}};
    bool rejected = false;
    try {
        static_cast<void>(harbor::sampleElevationRasters(inputs, srs, 1000, -2000, 10, 1, 1));
    } catch (const std::exception&) {
        rejected = true;
    }
    require(rejected, "Unreferenced input must not be silently interpreted as the scene CRS");
}

void testSrtmHgt(const fs::path& directory) {
    // A three-arc-second SRTM tile consists of 1201×1201 big-endian signed heights.
    constexpr int width = 1201;
    const auto path = directory / "N40W075.hgt";
    std::ofstream tile(path, std::ios::binary);
    std::array<char, width * 2> row{};
    for (std::size_t i = 1; i < row.size(); i += 2) {
        row[i] = 25;
    }
    for (int i = 0; i < width; ++i) {
        tile.write(row.data(), static_cast<std::streamsize>(row.size()));
    }
    tile.close();
    require(static_cast<bool>(tile), "Cannot write fixture SRTM tile");

    OGRSpatialReference scene;
    require(scene.SetWellKnownGeogCS("WGS84") == OGRERR_NONE &&
                scene.SetAE(40.5, -74.5, 0.0, 0.0) == OGRERR_NONE,
            "Cannot construct local projection for the test SRTM tile");
    scene.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    const std::array inputs{harbor::ElevationRaster{path, -1.5}};
    const auto result = harbor::sampleElevationRasters(inputs, scene, 0, 0, 12, 1, 1);
    require(result.size() == 1, "SRTM raster result dimensions mismatch");
    requireNear(result.front(), 23.5, 0.001, "Cannot read SRTM HGT elevations in metre units");
}

void testCacheInputs(const fs::path& directory) {
    const auto base = directory / "fixture.000";
    std::ofstream chart(base, std::ios::binary);
    chart << "Synthetic fingerprint input";
    chart.close();
    require(static_cast<bool>(chart), "Cannot create fixture chart");

    const auto first = directory / "cache-first.tif";
    const auto second = directory / "cache-second.tif";
    const auto srs = epsg(32618);
    constexpr std::array transform{995.0, 10.0, 0.0, 2005.0, 0.0, -10.0};
    std::array firstPixels{11.0f};
    std::array secondPixels{22.0f};
    writeRaster(first, 1, 1, transform, &srs, firstPixels);
    writeRaster(second, 1, 1, transform, &srs, secondPixels);

    const std::array inputs{harbor::ElevationRaster{first}, harbor::ElevationRaster{second, 0.5}};
    const auto original = harbor::chartFingerprint(base, 12.0, 0.0, inputs);
    require(original != harbor::chartFingerprint(base, 12.0, 0.0), "Raster inputs do not affect cache key");
    const std::array reordered{inputs[1], inputs[0]};
    require(original != harbor::chartFingerprint(base, 12.0, 0.0, reordered),
            "Raster priority does not affect cache key");
    auto offsetChanged = inputs;
    offsetChanged[1].offsetMeters = 1.0;
    require(original != harbor::chartFingerprint(base, 12.0, 0.0, offsetChanged),
            "Raster datum offset does not affect cache key");

    secondPixels.front() += 1.0f;
    writeRaster(second, 1, 1, transform, &srs, secondPixels);
    const auto pixelsChanged = harbor::chartFingerprint(base, 12.0, 0.0, inputs);
    require(original != pixelsChanged, "Raster content does not affect cache key");

    std::ofstream sidecar(second.string() + ".aux.xml");
    sidecar << "<PAMDataset><PAMRasterBand band=\"1\"><NoDataValue>23</NoDataValue>"
               "</PAMRasterBand></PAMDataset>";
    sidecar.close();
    require(static_cast<bool>(sidecar), "Cannot create fixture raster sidecar");
    require(pixelsChanged != harbor::chartFingerprint(base, 12.0, 0.0, inputs),
            "Raster metadata sidecar does not affect cache key");
}

} // namespace

int main() {
    try {
        GDALAllRegister();
        const TemporaryDirectory output;
        testCoverageAndPriority(output.path());
        testInterpolationAndUnits(output.path());
        testGeographicInput(output.path());
        testMissingCrs(output.path());
        testSrtmHgt(output.path());
        testCacheInputs(output.path());
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
