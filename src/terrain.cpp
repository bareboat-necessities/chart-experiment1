#include "terrain.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

#include <cpl_error.h>
#include <gdal_alg.h>
#include <gdal_priv.h>
#include <ogrsf_frmts.h>

namespace harbor {
namespace {

constexpr std::size_t maxGridNodes = 750'000;
constexpr std::size_t maxSamples = 1'000'000;
constexpr std::uint32_t invalidIndex = std::numeric_limits<std::uint32_t>::max();

using Dataset = std::unique_ptr<GDALDataset, decltype(&GDALClose)>;
using Transform = std::unique_ptr<OGRCoordinateTransformation, decltype(&OCTDestroyCoordinateTransformation)>;
using Feature = std::unique_ptr<OGRFeature, decltype(&OGRFeature::DestroyFeature)>;
using Geometry = std::unique_ptr<OGRGeometry>;

struct DepthRange {
    std::optional<double> shallow;
    std::optional<double> deep;

    bool accepts(double depth) const {
        constexpr double rounding = 0.05;
        return (!shallow || depth >= *shallow - rounding) && (!deep || depth <= *deep + rounding);
    }

    double clamp(double depth) const {
        if (shallow) {
            depth = std::max(depth, *shallow);
        }
        if (deep) {
            depth = std::min(depth, *deep);
        }
        return depth;
    }
};

struct DepthArea {
    Geometry geometry;
    DepthRange depth;
    double area;
    bool dredged;
};

struct Bathymetry {
    std::vector<Geometry> coverage;
    std::vector<Geometry> exclusions;
    std::vector<Geometry> land;
    std::vector<DepthArea> depthAreas;
};

struct Sample {
    double x;
    double z;
    double depth;
    bool sounding;

    double axis(int axisIndex) const {
        return axisIndex == 0 ? x : z;
    }
};

struct Grid {
    double x0;
    double z0;
    double step;
    int width;
    int height;

    std::size_t size() const {
        return static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    }

    std::size_t index(int column, int row) const {
        return static_cast<std::size_t>(row) * static_cast<std::size_t>(width) +
               static_cast<std::size_t>(column);
    }

    double x(int column) const { return x0 + column * step; }
    double z(int row) const { return z0 + row * step; }

    double xAt(std::size_t index) const {
        return x(static_cast<int>(index % static_cast<std::size_t>(width)));
    }

    double zAt(std::size_t index) const {
        return z(static_cast<int>(index / static_cast<std::size_t>(width)));
    }
};

enum class Material {
    uncharted,
    water,
    land,
};

struct Node {
    Material material = Material::uncharted;
    float y = 0.0F;
};

template<class Visit>
void visitFeatures(GDALDataset& dataset, const char* name, Visit visit) {
    OGRLayer* layer = dataset.GetLayerByName(name);
    if (layer == nullptr) {
        return;
    }
    layer->ResetReading();
    CPLErrorReset();
    while (auto feature = Feature(layer->GetNextFeature(), &OGRFeature::DestroyFeature)) {
        const OGRGeometry* geometry = feature->GetGeometryRef();
        if (geometry && !geometry->IsEmpty()) {
            visit(*feature, *geometry);
        }
    }
    if (CPLGetLastErrorType() >= CE_Failure) {
        throw std::runtime_error(std::string("Cannot read ENC layer ") + name + ": " + CPLGetLastErrorMsg());
    }
}

std::optional<double> field(const OGRFeature& feature, const char* name) {
    const int index = feature.GetFieldIndex(name);
    if (index < 0 || !feature.IsFieldSetAndNotNull(index)) {
        return std::nullopt;
    }
    const double value = feature.GetFieldAsDouble(index);
    return std::isfinite(value) && std::abs(value) <= 12'000.0 ? std::optional(value) : std::nullopt;
}

Dataset openCell(const std::filesystem::path& cell) {
    constexpr std::array<const char*, 2> drivers{"S57", nullptr};
    constexpr std::array<const char*, 4> options{
        "UPDATES=APPLY", "SPLIT_MULTIPOINT=OFF", "PRESERVE_EMPTY_NUMBERS=OFF", nullptr
    };
    auto* dataset = static_cast<GDALDataset*>(GDALOpenEx(cell.c_str(), GDAL_OF_VECTOR | GDAL_OF_VERBOSE_ERROR,
                                                         drivers.data(), options.data(), nullptr));
    if (!dataset) {
        throw std::runtime_error("Cannot open S-57 base cell " + cell.string() + ": " + CPLGetLastErrorMsg());
    }
    return Dataset(dataset, &GDALClose);
}

OGREnvelope geographicBounds(GDALDataset& dataset) {
    OGREnvelope bounds;
    visitFeatures(dataset, "M_COVR", [&](const OGRFeature& feature, const OGRGeometry& geometry) {
        if (field(feature, "CATCOV") == 1.0) {
            OGREnvelope featureBounds;
            geometry.getEnvelope(&featureBounds);
            bounds.Merge(featureBounds);
        }
    });
    if (!bounds.IsInit()) {
        for (const char* name : {"DEPARE", "DRGARE", "LNDARE"}) {
            visitFeatures(dataset, name, [&](const OGRFeature&, const OGRGeometry& geometry) {
                OGREnvelope featureBounds;
                geometry.getEnvelope(&featureBounds);
                bounds.Merge(featureBounds);
            });
        }
    }
    if (!bounds.IsInit()) {
        throw std::runtime_error("ENC has no usable geographic coverage or depth areas");
    }
    return bounds;
}

Transform localProjection(const OGREnvelope& bounds) {
    double longitude = (bounds.MinX + bounds.MaxX) * 0.5;
    if (bounds.MaxX - bounds.MinX > 180.0) {
        longitude = std::remainder(longitude + 180.0, 360.0);
    }
    const double latitude = (bounds.MinY + bounds.MaxY) * 0.5;

    OGRSpatialReference source;
    OGRSpatialReference target;
    if (source.SetWellKnownGeogCS("WGS84") != OGRERR_NONE ||
        target.SetWellKnownGeogCS("WGS84") != OGRERR_NONE ||
        target.SetAE(latitude, longitude, 0.0, 0.0) != OGRERR_NONE) {
        throw std::runtime_error("Cannot define local metric projection");
    }
    source.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    target.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    auto projection = Transform(OGRCreateCoordinateTransformation(&source, &target),
                                &OCTDestroyCoordinateTransformation);
    if (!projection) {
        throw std::runtime_error("Cannot create local metric projection");
    }
    return projection;
}

Geometry project(const OGRGeometry& geometry, OGRCoordinateTransformation& projection) {
    Geometry projected(geometry.clone());
    if (projected->transform(&projection) != OGRERR_NONE) {
        throw std::runtime_error("Cannot project ENC geometry into local meters");
    }
    return projected;
}

bool isPolygonal(const OGRGeometry& geometry) {
    const auto type = wkbFlatten(geometry.getGeometryType());
    return type == wkbPolygon || type == wkbMultiPolygon;
}

Bathymetry readBathymetry(GDALDataset& dataset, OGRCoordinateTransformation& projection) {
    Bathymetry result;
    visitFeatures(dataset, "M_COVR", [&](const OGRFeature& feature, const OGRGeometry& geometry) {
        if (!isPolygonal(geometry)) {
            return;
        }
        const auto category = field(feature, "CATCOV");
        if (category == 1.0) {
            result.coverage.push_back(project(geometry, projection));
        } else if (category == 2.0) {
            result.exclusions.push_back(project(geometry, projection));
        }
    });
    visitFeatures(dataset, "LNDARE", [&](const OGRFeature&, const OGRGeometry& geometry) {
        if (isPolygonal(geometry)) {
            result.land.push_back(project(geometry, projection));
        }
    });

    for (const char* name : {"DEPARE", "DRGARE"}) {
        const bool dredged = std::string_view(name) == "DRGARE";
        visitFeatures(dataset, name, [&](const OGRFeature& feature, const OGRGeometry& geometry) {
            if (!isPolygonal(geometry)) {
                return;
            }
            DepthRange range{field(feature, "DRVAL1"), field(feature, "DRVAL2")};
            if (range.shallow && range.deep && *range.shallow > *range.deep) {
                range = {};
            }
            Geometry projected = project(geometry, projection);
            OGREnvelope bounds;
            projected->getEnvelope(&bounds);
            const double footprint = (bounds.MaxX - bounds.MinX) * (bounds.MaxY - bounds.MinY);
            result.depthAreas.push_back({std::move(projected), range, footprint, dredged});
        });
    }
    if (result.depthAreas.empty()) {
        throw std::runtime_error("ENC has no depth-area polygons (DEPARE or DRGARE)");
    }
    std::stable_sort(result.depthAreas.begin(), result.depthAreas.end(),
                     [](const DepthArea& lhs, const DepthArea& rhs) {
                         if (lhs.dredged != rhs.dredged) {
                             return !lhs.dredged;
                         }
                         return lhs.area > rhs.area;
                     });
    return result;
}

Grid createGrid(const Bathymetry& data, double step) {
    OGREnvelope bounds;
    const auto merge = [&](const OGRGeometry& geometry) {
        OGREnvelope featureBounds;
        geometry.getEnvelope(&featureBounds);
        bounds.Merge(featureBounds);
    };
    if (data.coverage.empty()) {
        for (const auto& item : data.depthAreas) {
            merge(*item.geometry);
        }
        for (const auto& land : data.land) {
            merge(*land);
        }
    } else {
        for (const auto& area : data.coverage) {
            merge(*area);
        }
    }

    const double columns = std::ceil((bounds.MaxX - bounds.MinX) / step) + 1.0;
    const double rows = std::ceil((bounds.MaxY - bounds.MinY) / step) + 1.0;
    if (columns < 2.0 || rows < 2.0 || !std::isfinite(columns * rows)) {
        throw std::runtime_error("ENC has degenerate projected coverage");
    }
    if (columns * rows > static_cast<double>(maxGridNodes)) {
        const auto suggested = static_cast<int>(std::min(maxGridMeters, std::ceil(
            step * std::sqrt((columns * rows) / static_cast<double>(maxGridNodes)) + 1.0)));
        throw std::runtime_error("Terrain grid exceeds 750,000 nodes. Increase --grid-m (try " +
                                 std::to_string(suggested) + " or use a smaller ENC cell).");
    }
    return {bounds.MinX, -bounds.MaxY, step, static_cast<int>(columns), static_cast<int>(rows)};
}

class Rasterizer {
public:
    explicit Rasterizer(const Grid& grid)
        : grid_(grid), raster_(createRaster(grid), &GDALClose) {}

    void clear(double value) {
        if (raster_->GetRasterBand(1)->Fill(value) != CE_None) {
            throw std::runtime_error("Cannot initialize terrain mask raster");
        }
    }

    void burn(std::span<OGRGeometryH> shapes, std::span<double> values) {
        if (shapes.empty()) {
            return;
        }
        const int band = 1;
        const auto result = GDALRasterizeGeometries(raster_.get(), 1, &band, static_cast<int>(shapes.size()),
                                                     shapes.data(), nullptr, nullptr, values.data(),
                                                     nullptr, nullptr, nullptr);
        if (result != CE_None) {
            throw std::runtime_error("Cannot rasterize ENC terrain mask: " + std::string(CPLGetLastErrorMsg()));
        }
    }

    void burn(const std::vector<Geometry>& geometries, double value) {
        std::vector<OGRGeometryH> shapes;
        shapes.reserve(geometries.size());
        for (const auto& geometry : geometries) {
            shapes.push_back(OGRGeometry::ToHandle(geometry.get()));
        }
        std::vector values(shapes.size(), value);
        burn(shapes, values);
    }

    std::vector<std::int32_t> read() {
        std::vector<std::int32_t> values(grid_.size());
        const auto result = raster_->GetRasterBand(1)->RasterIO(GF_Read, 0, 0, grid_.width, grid_.height,
            values.data(), grid_.width, grid_.height, GDT_Int32, 0, 0);
        if (result != CE_None) {
            throw std::runtime_error("Cannot read ENC terrain mask raster");
        }
        return values;
    }

private:
    static GDALDataset* createRaster(const Grid& grid) {
        GDALDriver* driver = GetGDALDriverManager()->GetDriverByName("MEM");
        if (!driver) {
            throw std::runtime_error("GDAL in-memory raster driver is unavailable");
        }
        Dataset dataset(driver->Create("", grid.width, grid.height, 1, GDT_Int32, nullptr), &GDALClose);
        if (!dataset) {
            throw std::runtime_error("Cannot allocate terrain mask raster");
        }
        double transform[]{grid.x0 - 0.5 * grid.step, grid.step, 0.0,
                           -grid.z0 + 0.5 * grid.step, 0.0, -grid.step};
        if (dataset->SetGeoTransform(transform) != CE_None) {
            throw std::runtime_error("Cannot georeference terrain mask raster");
        }
        return dataset.release();
    }

    Grid grid_;
    Dataset raster_;
};

struct Masks {
    std::vector<std::int32_t> cover;
    std::vector<std::int32_t> water;

    bool isWater(std::size_t index) const {
        return cover[index] == 1 && water[index] > 0;
    }
};

Masks rasterize(const Bathymetry& data, const Grid& grid) {
    Rasterizer rasterizer(grid);
    rasterizer.clear(data.coverage.empty() ? 1.0 : 0.0);
    rasterizer.burn(data.coverage, 1.0);
    rasterizer.burn(data.exclusions, 0.0);

    auto cover = rasterizer.read();
    if (!data.land.empty()) {
        rasterizer.clear(0.0);
        rasterizer.burn(data.land, 1.0);
        const auto land = rasterizer.read();
        for (std::size_t i = 0; i < cover.size(); ++i) {
            if (cover[i] == 1 && land[i] == 1) {
                cover[i] = 2;
            }
        }
    }

    rasterizer.clear(0.0);
    std::vector<OGRGeometryH> shapes;
    std::vector<double> values;
    shapes.reserve(data.depthAreas.size());
    values.reserve(data.depthAreas.size());
    for (const auto& area : data.depthAreas) {
        shapes.push_back(OGRGeometry::ToHandle(area.geometry.get()));
        values.push_back(static_cast<double>(values.size() + 1));
    }
    rasterizer.burn(shapes, values);
    return {std::move(cover), rasterizer.read()};
}

void appendSample(std::vector<Sample>& samples, Sample sample) {
    if (!std::isfinite(sample.x) || !std::isfinite(sample.z) ||
        !std::isfinite(sample.depth) || std::abs(sample.depth) > 12'000.0) {
        return;
    }
    if (samples.size() == maxSamples) {
        throw std::runtime_error("ENC depth sample limit exceeded. Increase --grid-m or use a smaller cell.");
    }
    samples.push_back(sample);
}

void sampleSoundings(const OGRGeometry& geometry, std::vector<Sample>& samples) {
    const auto type = wkbFlatten(geometry.getGeometryType());
    if (type == wkbPoint) {
        const OGRPoint& point = *geometry.toPoint();
        if (point.Is3D() && !point.IsEmpty()) {
            appendSample(samples, {point.getX(), -point.getY(), point.getZ(), true});
        }
    } else if (type == wkbMultiPoint) {
        for (const auto* point : *geometry.toMultiPoint()) {
            sampleSoundings(*point, samples);
        }
    }
}

void sampleContour(const OGRGeometry& geometry, double depth, double spacing, std::vector<Sample>& samples) {
    const auto type = wkbFlatten(geometry.getGeometryType());
    if (type == wkbMultiLineString) {
        for (const auto* line : *geometry.toMultiLineString()) {
            sampleContour(*line, depth, spacing, samples);
        }
        return;
    }
    if (type != wkbLineString || geometry.IsEmpty()) {
        return;
    }

    const auto& line = *geometry.toLineString();
    appendSample(samples, {line.getX(0), -line.getY(0), depth, false});
    double nextSample = spacing;
    for (int i = 1; i < line.getNumPoints(); ++i) {
        const double x = line.getX(i - 1);
        const double z = -line.getY(i - 1);
        const double dx = line.getX(i) - x;
        const double dz = -line.getY(i) - z;
        const double distance = std::hypot(dx, dz);
        for (; nextSample <= distance; nextSample += spacing) {
            const double fraction = nextSample / distance;
            appendSample(samples, {x + fraction * dx, z + fraction * dz, depth, false});
        }
        nextSample -= distance;
    }
    if (nextSample < spacing * 0.65) {
        const int end = line.getNumPoints() - 1;
        appendSample(samples, {line.getX(end), -line.getY(end), depth, false});
    }
}

std::vector<Sample> readSamples(GDALDataset& dataset, OGRCoordinateTransformation& projection, double step) {
    std::vector<Sample> samples;
    visitFeatures(dataset, "SOUNDG", [&](const OGRFeature&, const OGRGeometry& geometry) {
        sampleSoundings(*project(geometry, projection), samples);
    });
    visitFeatures(dataset, "DEPCNT", [&](const OGRFeature& feature, const OGRGeometry& geometry) {
        if (const auto depth = field(feature, "VALDCO")) {
            sampleContour(*project(geometry, projection), *depth, step * 1.25, samples);
        }
    });
    return samples;
}

class SampleTree {
public:
    explicit SampleTree(std::vector<Sample> samples) : points_(std::move(samples)) {
        partition(points_.begin(), points_.end(), 0);
    }

    std::optional<double> depthAt(const Grid& grid, const Masks& masks, const DepthArea& area,
                                  double x, double z) const {
        const double radius = std::clamp(22.0 * grid.step, 200.0, 600.0);
        Candidates nearest(radius * radius);
        search(points_.begin(), points_.end(), 0, x, z, area.depth, nearest);
        std::sort_heap(nearest.values.begin(), nearest.end(), candidateOrder);

        double weightedDepth = 0.0;
        double totalWeight = 0.0;
        const double smoothing = 0.25 * grid.step;
        std::size_t used = 0;
        for (auto candidate = nearest.values.begin(); candidate != nearest.end() && used < 8; ++candidate) {
            if (candidate->distanceSquared < 1.0e-6) {
                return area.depth.clamp(candidate->sample->depth);
            }
            if (!visible(grid, masks, x, z, *candidate)) {
                continue;
            }
            const double importance = candidate->sample->sounding ? 2.0 : 1.0;
            const double weight = importance / (candidate->distanceSquared + smoothing * smoothing);
            weightedDepth += candidate->sample->depth * weight;
            totalWeight += weight;
            ++used;
        }
        if (totalWeight > 0.0) {
            return area.depth.clamp(weightedDepth / totalWeight);
        }
        if (area.depth.shallow && area.depth.deep) {
            return (*area.depth.shallow + *area.depth.deep) * 0.5;
        }
        if (area.dredged) {
            return area.depth.shallow;
        }
        return std::nullopt;
    }

private:
    struct Candidate {
        const Sample* sample;
        double distanceSquared;
    };

    static bool candidateOrder(const Candidate& lhs, const Candidate& rhs) {
        return std::tuple(lhs.distanceSquared, !lhs.sample->sounding, lhs.sample) <
               std::tuple(rhs.distanceSquared, !rhs.sample->sounding, rhs.sample);
    }

    struct Candidates {
        explicit Candidates(double radius) : radiusSquared(radius) {}

        std::array<Candidate, 16> values{};
        std::size_t count = 0;
        double radiusSquared;

        std::array<Candidate, 16>::iterator end() {
            return values.begin() + static_cast<std::ptrdiff_t>(count);
        }

        double limit() const {
            return count == values.size() ? values.front().distanceSquared : radiusSquared;
        }

        void consider(const Sample& sample, double distanceSquared) {
            const Candidate candidate{&sample, distanceSquared};
            if (count == values.size()) {
                if (!candidateOrder(candidate, values.front())) {
                    return;
                }
                std::pop_heap(values.begin(), end(), candidateOrder);
                values.back() = candidate;
            } else {
                values[count++] = candidate;
            }
            std::push_heap(values.begin(), end(), candidateOrder);
        }
    };

    static void partition(std::vector<Sample>::iterator first, std::vector<Sample>::iterator last, int axis) {
        if (last - first < 2) {
            return;
        }
        auto middle = first + (last - first) / 2;
        std::nth_element(first, middle, last, [axis](const Sample& lhs, const Sample& rhs) {
            return std::tuple(lhs.axis(axis), lhs.axis(1 - axis), !lhs.sounding, lhs.depth) <
                   std::tuple(rhs.axis(axis), rhs.axis(1 - axis), !rhs.sounding, rhs.depth);
        });
        partition(first, middle, 1 - axis);
        partition(middle + 1, last, 1 - axis);
    }

    static void search(std::vector<Sample>::const_iterator first, std::vector<Sample>::const_iterator last,
                       int axis, double x, double z, const DepthRange& depth, Candidates& nearest) {
        if (first == last) {
            return;
        }
        const auto middle = first + (last - first) / 2;
        const double dx = x - middle->x;
        const double dz = z - middle->z;
        const double split = axis == 0 ? dx : dz;
        const double distanceSquared = dx * dx + dz * dz;
        if (distanceSquared <= nearest.limit() && depth.accepts(middle->depth)) {
            nearest.consider(*middle, distanceSquared);
        }
        if (split < 0.0) {
            search(first, middle, 1 - axis, x, z, depth, nearest);
            if (split * split <= nearest.limit()) {
                search(middle + 1, last, 1 - axis, x, z, depth, nearest);
            }
        } else {
            search(middle + 1, last, 1 - axis, x, z, depth, nearest);
            if (split * split <= nearest.limit()) {
                search(first, middle, 1 - axis, x, z, depth, nearest);
            }
        }
    }

    static bool visible(const Grid& grid, const Masks& masks, double x, double z, const Candidate& candidate) {
        const int steps = static_cast<int>(std::ceil(2.0 * std::sqrt(candidate.distanceSquared) / grid.step));
        if (steps <= 1) {
            return true;
        }
        const auto& sample = *candidate.sample;
        const double startColumn = (x - grid.x0) / grid.step;
        const double startRow = (z - grid.z0) / grid.step;
        const double columnStep = (sample.x - x) / (grid.step * steps);
        const double rowStep = (sample.z - z) / (grid.step * steps);
        for (int step = 1; step < steps; ++step) {
            const int column = static_cast<int>(std::floor(startColumn + columnStep * step + 0.5));
            const int row = static_cast<int>(std::floor(startRow + rowStep * step + 0.5));
            if (column < 0 || row < 0 || column >= grid.width || row >= grid.height ||
                !masks.isWater(grid.index(column, row))) {
                return false;
            }
        }
        return true;
    }

    std::vector<Sample> points_;
};

std::vector<Node> sampleGrid(const Bathymetry& data, const Grid& grid, const Masks& masks,
                             const SampleTree& samples) {
    std::vector<Node> nodes(grid.size());
    for (int row = 0; row < grid.height; ++row) {
        for (int column = 0; column < grid.width; ++column) {
            const auto i = grid.index(column, row);
            if (masks.cover[i] == 2) {
                nodes[i] = {Material::land, 0.0F};
            } else if (masks.isWater(i)) {
                const auto areaIndex = static_cast<std::size_t>(masks.water[i] - 1);
                const auto depth = samples.depthAt(grid, masks, data.depthAreas[areaIndex],
                                                   grid.x(column), grid.z(row));
                if (depth) {
                    nodes[i] = {Material::water, static_cast<float>(-*depth)};
                }
            }
        }
    }
    return nodes;
}

class Surface {
public:
    Surface(const Grid& grid, std::span<const Node> nodes)
        : grid_(grid), nodes_(nodes), vertexIndices_(grid.size(), invalidIndex) {
        mesh_.vertices.reserve(grid.size());
        mesh_.indices.reserve(grid.size() * 6);
    }

    Mesh triangulate() {
        for (int row = 0; row < grid_.height - 1; ++row) {
            for (int column = 0; column < grid_.width - 1; ++column) {
                const auto northwest = grid_.index(column, row);
                const auto northeast = grid_.index(column + 1, row);
                const auto southwest = grid_.index(column, row + 1);
                const auto southeast = grid_.index(column + 1, row + 1);
                triangle({northwest, southwest, northeast});
                triangle({northeast, southwest, southeast});
            }
        }
        if (!hasWater_) {
            throw std::runtime_error("No charted seabed survived terrain sampling. Try a finer --grid-m.");
        }
        computeNormals();
        return std::move(mesh_);
    }

private:
    using Triangle = std::array<std::size_t, 3>;

    std::uint32_t vertex(double x, float y, double z, Material material) {
        const auto index = static_cast<std::uint32_t>(mesh_.vertices.size());
        const float materialCode = material == Material::land ? 1.0F : 0.0F;
        mesh_.vertices.push_back({static_cast<float>(x), y, static_cast<float>(z), 0, 0, 0, materialCode});
        return index;
    }

    std::uint32_t nodeVertex(std::size_t node) {
        auto& vertexIndex = vertexIndices_[node];
        if (vertexIndex == invalidIndex) {
            vertexIndex = vertex(grid_.xAt(node), nodes_[node].y, grid_.zAt(node), nodes_[node].material);
        }
        return vertexIndex;
    }

    std::uint32_t coastVertex(std::size_t a, std::size_t b, Material material) {
        const auto [lower, upper] = std::minmax(a, b);
        const auto key = (static_cast<std::uint64_t>(lower) << 32) | static_cast<std::uint64_t>(upper);
        auto [edge, inserted] = coastVertices_.try_emplace(key);
        if (inserted) {
            const double x = (grid_.xAt(a) + grid_.xAt(b)) * 0.5;
            const double z = (grid_.zAt(a) + grid_.zAt(b)) * 0.5;
            edge->second = {vertex(x, 0.0F, z, Material::water), vertex(x, 0.0F, z, Material::land)};
        }
        return edge->second[material == Material::land ? 1 : 0];
    }

    void emit(std::uint32_t a, std::uint32_t b, std::uint32_t c, Material material) {
        mesh_.indices.insert(mesh_.indices.end(), {a, b, c});
        hasWater_ |= material == Material::water;
    }

    void clipCoast(const Triangle& corners, Material material) {
        std::array<std::uint32_t, 4> polygon{};
        std::size_t size = 0;
        auto previous = corners.back();
        for (const auto current : corners) {
            const bool previousInside = nodes_[previous].material == material;
            const bool currentInside = nodes_[current].material == material;
            if (previousInside != currentInside) {
                polygon[size++] = coastVertex(previous, current, material);
            }
            if (currentInside) {
                polygon[size++] = nodeVertex(current);
            }
            previous = current;
        }
        for (std::size_t i = 2; i < size; ++i) {
            emit(polygon[0], polygon[i - 1], polygon[i], material);
        }
    }

    void triangle(const Triangle& corners) {
        const auto a = nodes_[corners[0]].material;
        const auto b = nodes_[corners[1]].material;
        const auto c = nodes_[corners[2]].material;
        if (a == Material::uncharted || b == Material::uncharted || c == Material::uncharted) {
            return;
        }
        if (a == b && a == c) {
            const auto first = nodeVertex(corners[0]);
            const auto second = nodeVertex(corners[1]);
            const auto third = nodeVertex(corners[2]);
            emit(first, second, third, a);
        } else {
            clipCoast(corners, Material::water);
            clipCoast(corners, Material::land);
        }
    }

    void computeNormals() {
        for (std::size_t i = 0; i < mesh_.indices.size(); i += 3) {
            auto& a = mesh_.vertices[mesh_.indices[i]];
            auto& b = mesh_.vertices[mesh_.indices[i + 1]];
            auto& c = mesh_.vertices[mesh_.indices[i + 2]];
            const float bx = b.x - a.x;
            const float by = b.y - a.y;
            const float bz = b.z - a.z;
            const float cx = c.x - a.x;
            const float cy = c.y - a.y;
            const float cz = c.z - a.z;
            const float nx = by * cz - bz * cy;
            const float ny = bz * cx - bx * cz;
            const float nz = bx * cy - by * cx;
            for (auto* target : {&a, &b, &c}) {
                target->nx += nx;
                target->ny += ny;
                target->nz += nz;
            }
        }
        for (auto& vertex : mesh_.vertices) {
            const float magnitude = std::hypot(vertex.nx, vertex.ny, vertex.nz);
            if (magnitude > 0.0F) {
                vertex.nx /= magnitude;
                vertex.ny /= magnitude;
                vertex.nz /= magnitude;
            } else {
                vertex.ny = 1.0F;
            }
        }
    }

    Grid grid_;
    std::span<const Node> nodes_;
    std::vector<std::uint32_t> vertexIndices_;
    std::unordered_map<std::uint64_t, std::array<std::uint32_t, 2>> coastVertices_;
    Mesh mesh_;
    bool hasWater_ = false;
};

} // namespace

Mesh buildTerrain(const std::filesystem::path& cell, double gridMeters) {
    if (!std::isfinite(gridMeters) || gridMeters < minGridMeters || gridMeters > maxGridMeters) {
        throw std::runtime_error("Terrain grid spacing must be between 2 and 500 meters");
    }
    GDALAllRegister();
    const auto dataset = openCell(cell);
    const auto projection = localProjection(geographicBounds(*dataset));
    const auto bathymetry = readBathymetry(*dataset, *projection);
    const auto grid = createGrid(bathymetry, gridMeters);
    const auto masks = rasterize(bathymetry, grid);
    const SampleTree samples(readSamples(*dataset, *projection, gridMeters));
    const auto nodes = sampleGrid(bathymetry, grid, masks, samples);
    return Surface(grid, nodes).triangulate();
}

} // namespace harbor
