#include "cache.hpp"
#include "camera.hpp"
#include "renderer.hpp"
#include "terrain.hpp"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using harbor::Camera;
using harbor::Mesh;
using harbor::TerrainStyle;
using Clock = std::chrono::steady_clock;

constexpr std::string_view demoCell = "data/ENC_ROOT/US5BOSCD/US5BOSCD.000";
constexpr float minDepthExaggeration = 1.0f;
constexpr float minLandExaggeration = 0.1f;
constexpr float maxExaggeration = 25.0f;

struct Options {
    fs::path cell{demoCell};
    fs::path cacheDirectory;
    double gridMeters{12.0};
    double elevationOffsetMeters{};
    std::vector<harbor::ElevationRaster> rasters;
    float depthExaggeration{12.0f};
    float landExaggeration{1.0f};
    TerrainStyle style{TerrainStyle::underwater};
    int frames{};
    bool cache{true};
    bool prepare{};
    bool validation{};
    bool help{};
};

void printHelp() {
    std::cout <<
        "Usage: harbor-flyover [options] [ENC cell.000]\n"
        "Default cell: " << demoCell << " (get it with scripts/download-demo.sh)\n\n"
        "  --grid-m N           Terrain sample spacing in metres (2–500, default 12)\n"
        "  --elevation-offset-m N  Add N metres to align chart elevations to sounding datum\n"
        "  --dem PATH           Land elevations from local GeoTIFF or SRTM HGT (repeatable)\n"
        "  --dem-offset-m N     Add N metres to elevations from the preceding --dem\n"
        "  --depth-exaggeration N  Seabed relief multiplier (1–25, default 12)\n"
        "  --land-exaggeration N   Land relief multiplier (0.1–25, default 1)\n"
        "  --exaggeration N        Set both relief multipliers (1–25)\n"
        "  --style STYLE        underwater, depth, relief, or contours (default underwater)\n"
        "  --prepare            Build or verify the mesh cache without opening a window\n"
        "  --cache-dir PATH     Override the XDG cache directory\n"
        "  --no-cache           Build without reading or writing the cache\n"
        "  --frames N           Exit after N submitted frames\n"
        "  --validation         Enable the Khronos Vulkan validation layer\n"
        "  -h, --help           Show this help\n\n"
        "WASD fly  |  Q/E down/up  |  Shift boost  |  Right drag or arrows look\n"
        "T tour  |  Space pause tour  |  Home restart tour  |  V style  |  -/= depth  |  [/] land  |  Esc quit\n";
}

TerrainStyle parseStyle(std::string_view value) {
    if (value == "underwater") {
        return TerrainStyle::underwater;
    }
    if (value == "depth") {
        return TerrainStyle::depth;
    }
    if (value == "relief") {
        return TerrainStyle::relief;
    }
    if (value == "contours") {
        return TerrainStyle::contours;
    }
    throw std::runtime_error("Unknown terrain style: " + std::string(value) +
                             ". Use underwater, depth, relief, or contours.");
}

template <typename T>
T number(std::string_view input, std::string_view name, T minimum, T maximum) {
    T value{};
    auto [end, error] = std::from_chars(input.data(), input.data() + input.size(), value);
    if (error != std::errc{} || end != input.data() + input.size() ||
        !std::isfinite(value) || value < minimum || value > maximum) {
        throw std::runtime_error("Invalid value for " + std::string(name) + ": " + std::string(input));
    }
    return value;
}

fs::path defaultCacheDirectory() {
    if (const auto* xdg = std::getenv("XDG_CACHE_HOME"); xdg && fs::path(xdg).is_absolute()) {
        return fs::path(xdg) / "chart-experiment1";
    }
    if (const auto* home = std::getenv("HOME"); home && fs::path(home).is_absolute()) {
        return fs::path(home) / ".cache" / "chart-experiment1";
    }
    return {};
}

Options parseOptions(int argc, char** argv) {
    Options options;
    options.cacheDirectory = defaultCacheDirectory();
    bool positionalOnly = false;
    bool haveCell = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const auto value = [&] {
            if (++i >= argc) {
                throw std::runtime_error("Missing value for " + std::string(arg));
            }
            return std::string_view(argv[i]);
        };
        if (!positionalOnly && arg.starts_with('-')) {
            if (arg == "--") {
                positionalOnly = true;
            } else if (arg == "--help" || arg == "-h") {
                options.help = true;
            } else if (arg == "--prepare") {
                options.prepare = true;
            } else if (arg == "--validation") {
                options.validation = true;
            } else if (arg == "--no-cache") {
                options.cache = false;
            } else if (arg == "--cache-dir") {
                options.cacheDirectory = fs::path(value());
                if (options.cacheDirectory.empty()) {
                    throw std::runtime_error("--cache-dir requires a nonempty directory");
                }
            } else if (arg == "--grid-m") {
                options.gridMeters = number(value(), arg, harbor::minGridMeters, harbor::maxGridMeters);
            } else if (arg == "--elevation-offset-m") {
                options.elevationOffsetMeters = number(value(), arg, -harbor::maxElevationOffsetMeters,
                                                       harbor::maxElevationOffsetMeters);
            } else if (arg == "--dem") {
                const fs::path raster(value());
                if (raster.empty()) {
                    throw std::runtime_error("--dem requires a local elevation raster");
                }
                options.rasters.push_back({raster});
            } else if (arg == "--dem-offset-m") {
                if (options.rasters.empty()) {
                    throw std::runtime_error("--dem-offset-m must follow a --dem option");
                }
                options.rasters.back().offsetMeters = number(
                    value(), arg, -harbor::maxElevationOffsetMeters, harbor::maxElevationOffsetMeters);
            } else if (arg == "--exaggeration") {
                const float scale = number(value(), arg, minDepthExaggeration, maxExaggeration);
                options.depthExaggeration = scale;
                options.landExaggeration = scale;
            } else if (arg == "--depth-exaggeration") {
                options.depthExaggeration = number(value(), arg, minDepthExaggeration, maxExaggeration);
            } else if (arg == "--land-exaggeration") {
                options.landExaggeration = number(value(), arg, minLandExaggeration, maxExaggeration);
            } else if (arg == "--style") {
                options.style = parseStyle(value());
            } else if (arg == "--frames") {
                options.frames = number(value(), arg, 1, 1'000'000);
            } else {
                throw std::runtime_error("Unknown option: " + std::string(arg));
            }
        } else {
            if (haveCell) {
                throw std::runtime_error("Pass one ENC cell per run");
            }
            options.cell = fs::path(arg);
            haveCell = true;
        }
    }
    if (options.prepare && (!options.cache || options.cacheDirectory.empty())) {
        throw std::runtime_error("--prepare requires an enabled cache directory");
    }
    return options;
}

void reportMesh(std::string_view action, const Mesh& mesh, Clock::time_point start) {
    const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    std::cout << action << ": " << mesh.vertices.size() << " vertices, "
              << mesh.indices.size() / 3 << " triangles (" << elapsed << " ms)\n";
}

Mesh loadMesh(const Options& options) {
    if (options.cell.extension() != ".000" || !fs::is_regular_file(options.cell)) {
        throw std::runtime_error("Cannot find an S-57 base .000 cell at " + options.cell.string() +
                                 ". Run scripts/download-demo.sh or pass a chart path.");
    }

    auto start = Clock::now();
    std::string fingerprint;
    fs::path path;
    if (options.cache && !options.cacheDirectory.empty()) {
        try {
            fingerprint = harbor::chartFingerprint(options.cell, options.gridMeters,
                                                   options.elevationOffsetMeters, options.rasters);
            path = options.cacheDirectory / (options.cell.stem().string() + "-" + fingerprint + ".mesh");
            if (auto cached = harbor::readCache(path, fingerprint)) {
                reportMesh("Cache hit", *cached, start);
                return std::move(*cached);
            }
        } catch (const std::exception& error) {
            if (options.prepare) {
                throw;
            }
            std::cerr << "Cache unavailable: " << error.what() << '\n';
        }
    }

    start = Clock::now();
    auto mesh = harbor::buildTerrain(options.cell, options.gridMeters,
                                    options.elevationOffsetMeters, options.rasters);
    reportMesh("Built terrain", mesh, start);
    if (!path.empty()) {
        try {
            if (fingerprint != harbor::chartFingerprint(options.cell, options.gridMeters,
                                                       options.elevationOffsetMeters, options.rasters)) {
                throw std::runtime_error("Terrain sources changed while building the mesh; run again");
            }
            harbor::writeCache(path, fingerprint, mesh);
            std::cout << "Cached mesh: " << path << '\n';
        } catch (const std::exception& error) {
            if (options.prepare) {
                throw;
            }
            std::cerr << "Could not cache terrain: " << error.what() << '\n';
        }
    }
    return mesh;
}

class GlfwSession {
public:
    GlfwSession() {
        glfwSetErrorCallback([](int, const char* text) { std::cerr << "GLFW: " << text << '\n'; });
        if (glfwInit() != GLFW_TRUE) {
            throw std::runtime_error("Cannot initialize GLFW; a Linux desktop session is required");
        }
    }

    ~GlfwSession() { glfwTerminate(); }

    GlfwSession(const GlfwSession&) = delete;
    GlfwSession& operator=(const GlfwSession&) = delete;
};

struct Input {
    Camera& camera;
    float depthExaggeration;
    float landExaggeration;
    TerrainStyle style;
    std::optional<std::pair<double, double>> cursor;
};

TerrainStyle nextStyle(TerrainStyle style) {
    switch (style) {
        case TerrainStyle::underwater: return TerrainStyle::depth;
        case TerrainStyle::depth: return TerrainStyle::relief;
        case TerrainStyle::relief: return TerrainStyle::contours;
        case TerrainStyle::contours: return TerrainStyle::underwater;
    }
    return TerrainStyle::underwater;
}

void keyPressed(GLFWwindow* window, int key, int, int action, int) {
    if (action != GLFW_PRESS) {
        return;
    }
    auto& input = *static_cast<Input*>(glfwGetWindowUserPointer(window));
    switch (key) {
        case GLFW_KEY_ESCAPE: glfwSetWindowShouldClose(window, GLFW_TRUE); break;
        case GLFW_KEY_T: input.camera.toggleTour(); break;
        case GLFW_KEY_SPACE: input.camera.togglePause(); break;
        case GLFW_KEY_HOME: input.camera.reset(); break;
        case GLFW_KEY_V:
            input.style = nextStyle(input.style);
            input.camera.setUnderwater(input.style == TerrainStyle::underwater);
            break;
        case GLFW_KEY_MINUS:
            input.depthExaggeration = std::max(minDepthExaggeration, input.depthExaggeration - 1.0f);
            break;
        case GLFW_KEY_EQUAL:
            input.depthExaggeration = std::min(maxExaggeration, input.depthExaggeration + 1.0f);
            break;
        case GLFW_KEY_LEFT_BRACKET:
            input.landExaggeration = std::max(minLandExaggeration, input.landExaggeration - 0.25f);
            break;
        case GLFW_KEY_RIGHT_BRACKET:
            input.landExaggeration = std::min(maxExaggeration, input.landExaggeration + 0.25f);
            break;
        default: break;
    }
}

void cursorMoved(GLFWwindow* window, double x, double y) {
    auto& input = *static_cast<Input*>(glfwGetWindowUserPointer(window));
    if (glfwGetMouseButton(window, GLFW_MOUSE_BUTTON_RIGHT) != GLFW_PRESS) {
        input.cursor.reset();
        return;
    }
    if (input.cursor) {
        const auto [oldX, oldY] = *input.cursor;
        input.camera.look(static_cast<float>(x - oldX) * 0.004f,
                          static_cast<float>(oldY - y) * 0.004f);
    }
    input.cursor.emplace(x, y);
}

bool movementHeld(GLFWwindow* window) {
    for (const int key : {GLFW_KEY_RIGHT, GLFW_KEY_LEFT, GLFW_KEY_UP, GLFW_KEY_DOWN, GLFW_KEY_W, GLFW_KEY_S,
                          GLFW_KEY_D, GLFW_KEY_A, GLFW_KEY_E, GLFW_KEY_Q}) {
        if (glfwGetKey(window, key) == GLFW_PRESS) {
            return true;
        }
    }
    return false;
}

void pollMovement(GLFWwindow* window, Camera& camera, float dt, float depthExaggeration) {
    const auto pressed = [window](int key) { return glfwGetKey(window, key) == GLFW_PRESS; };
    const auto axis = [&](int positive, int negative) {
        return static_cast<float>(pressed(positive)) - static_cast<float>(pressed(negative));
    };
    const float yaw = axis(GLFW_KEY_RIGHT, GLFW_KEY_LEFT);
    const float pitch = axis(GLFW_KEY_UP, GLFW_KEY_DOWN);
    if (yaw != 0 || pitch != 0) {
        camera.look(yaw * 1.1f * dt, pitch * 1.1f * dt);
    }
    const float forward = axis(GLFW_KEY_W, GLFW_KEY_S);
    const float side = axis(GLFW_KEY_D, GLFW_KEY_A);
    const float vertical = axis(GLFW_KEY_E, GLFW_KEY_Q);
    if (forward != 0 || side != 0 || vertical != 0) {
        const auto boost = pressed(GLFW_KEY_LEFT_SHIFT) || pressed(GLFW_KEY_RIGHT_SHIFT);
        camera.move(forward, side, vertical, boost ? 3.0f : 1.0f, dt, depthExaggeration);
    }
}

void runViewer(const Options& options, const Mesh& mesh) {
    const GlfwSession glfw;
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    const std::string title = "Harbor Flyover | NOAA ENC " + options.cell.stem().string() +
                              " | WASD fly, V style, -/= depth, [/] land";
    std::unique_ptr<GLFWwindow, decltype(&glfwDestroyWindow)> window{
        glfwCreateWindow(1280, 800, title.c_str(), nullptr, nullptr), glfwDestroyWindow
    };
    if (!window) {
        throw std::runtime_error("Cannot create the viewer window");
    }

    Camera camera(mesh);
    camera.setUnderwater(options.style == TerrainStyle::underwater);
    Input input{camera, options.depthExaggeration, options.landExaggeration, options.style, {}};
    glfwSetWindowUserPointer(window.get(), &input);
    glfwSetKeyCallback(window.get(), keyPressed);
    glfwSetCursorPosCallback(window.get(), cursorMoved);
    glfwSetMouseButtonCallback(window.get(), [](GLFWwindow* active, int button, int, int) {
        if (button == GLFW_MOUSE_BUTTON_RIGHT) {
            auto& state = *static_cast<Input*>(glfwGetWindowUserPointer(active));
            state.cursor.reset();
        }
    });

    harbor::Renderer renderer(window.get(), mesh, options.validation);
    auto lastFrame = Clock::now();
    int frames{};
    bool idle = false;
    while (!glfwWindowShouldClose(window.get())) {
        // With the tour paused and no flight key held, nothing changes until
        // input arrives: sleep instead of redrawing an identical frame.
        if (idle) {
            glfwWaitEvents();
            lastFrame = Clock::now();
        } else {
            glfwPollEvents();
        }
        if (glfwWindowShouldClose(window.get())) {
            break;
        }
        int width{}, height{};
        glfwGetFramebufferSize(window.get(), &width, &height);
        if (width == 0 || height == 0) {
            // This wait may consume the restore event, so draw on the next pass.
            glfwWaitEvents();
            lastFrame = Clock::now();
            idle = false;
            continue;
        }
        const auto now = Clock::now();
        const auto dt = std::min(std::chrono::duration<float>(now - lastFrame).count(), 0.1f);
        lastFrame = now;
        pollMovement(window.get(), camera, dt, input.depthExaggeration);
        camera.advance(dt);
        const float aspect = static_cast<float>(width) / static_cast<float>(height);
        const bool submitted = renderer.draw(
            camera.frame(aspect, input.depthExaggeration, input.landExaggeration, input.style));
        if (submitted && options.frames > 0 && ++frames == options.frames) {
            std::cout << "Submitted " << frames << " Vulkan frames\n";
            break;
        }
        idle = submitted && options.frames == 0 && !renderer.needsRedraw() && !camera.animating() &&
               !movementHeld(window.get());
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        const auto options = parseOptions(argc, argv);
        if (options.help) {
            printHelp();
            return EXIT_SUCCESS;
        }
        const auto mesh = loadMesh(options);
        if (!options.prepare) {
            runViewer(options, mesh);
        }
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << "harbor-flyover: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
