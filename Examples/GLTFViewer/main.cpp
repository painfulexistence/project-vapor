// ============================================================================
// GLTFViewer — fly-camera viewer for glTF/GLB models through the SceneBlueprint
// import line (AssetManager::loadModel -> instantiate). The sibling of
// USDViewer; loadModel() dispatches by extension, so both share one path.
//
// A model file decodes into a SceneBlueprint (node hierarchy = entities,
// meshes/materials/images = payload) and instantiate() turns it into entt
// entities that draw as GPU instances.
//
// An ImGui model picker lists the .gltf/.glb files under Res/models (via
// FileSystem::list) and swaps to the one you click. The model lives in one
// slot: picking destroys the current model's entity subtree and instantiates the
// new one — no accumulation. A failed import just leaves the slot empty.
//
// Models (fetch the Khronos samples with scripts/downloadGLTFSamples.sh):
//   - models/cube.gltf — tiny committed sample.
//   - DamagedHelmet / DragonAttenuation / BoomBox — downloaded, not committed.
//
// Controls: WASD move, R/F up/down, IJKL look, LShift sprint, Esc quit; click a
// model in the picker. (--vulkan / --metal pick the backend.)
//
// Options:
//   <file.glb>            open this model first (any path)
//   --meshlets            GPU-driven task/mesh shader path (for large scenes)
//   --occlusion           ... with Hi-Z occlusion culling
//   --eye x,y,z           start position          --look yaw,pitch  in degrees
//   --sky file.hdr        light the scene with this environment instead of the built-in sky
//   --screenshot out.png  write one frame without the UI, print its CPU cost, and quit
//   --frames n            ... after n frames (default 60: the sky's IBL bake is done)
// ============================================================================

#include "Vapor/asset_manager.hpp"
#include "Vapor/components.hpp"
#include "Vapor/engine_core.hpp"
#include "Vapor/file_system.hpp"
#include "Vapor/input_manager.hpp"
#include "Vapor/irenderer.hpp"
#include "Vapor/render_scene.hpp"
#include "Vapor/scene_blueprint.hpp"
#include "Vapor/systems.hpp"

#include <SDL3/SDL.h>
#include <cstdio>
#include <cstring>
#include <entt/entt.hpp>
#include <filesystem>
#include <fmt/core.h>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <memory>
#include <stb_image_write.h>
#include <string>
#include <unordered_set>
#include <vector>

#include "backends/imgui_impl_sdl3.h"
#include "imgui.h"

namespace {

// ECS fly-camera driver — same demo-local system as Examples/USDViewer
// (game systems live in the app layer; the engine provides the components).
// perspectiveZO because the RHI's clip depth is [0,1] on both backends.
struct FlyCameraSystem {
    static void update(entt::registry& reg, const Vapor::InputState& input, float deltaTime) {
        auto view = reg.view<Vapor::VirtualCameraComponent, Vapor::FlyCameraComponent>();
        for (auto entity : view) {
            auto& cam = view.get<Vapor::VirtualCameraComponent>(entity);
            auto& fly = view.get<Vapor::FlyCameraComponent>(entity);
            if (!cam.isActive) continue;

            glm::vec2 look = input.getVector(Vapor::InputAction::LookLeft, Vapor::InputAction::LookRight,
                                             Vapor::InputAction::LookDown, Vapor::InputAction::LookUp);
            glm::vec2 move = input.getVector(Vapor::InputAction::StrafeLeft, Vapor::InputAction::StrafeRight,
                                             Vapor::InputAction::MoveBackward, Vapor::InputAction::MoveForward);
            float vertical = input.getAxis(Vapor::InputAction::MoveDown, Vapor::InputAction::MoveUp);
            float moveSpeed = fly.moveSpeed * (input.isHeld(Vapor::InputAction::Sprint) ? 4.0f : 1.0f);

            fly.pitch -= look.y * fly.rotateSpeed * deltaTime;
            fly.yaw -= look.x * fly.rotateSpeed * deltaTime;
            fly.pitch = glm::clamp(fly.pitch, -89.0f, 89.0f);

            cam.rotation = glm::quat(glm::vec3(glm::radians(-fly.pitch), glm::radians(fly.yaw - 90.0f), 0.0f));
            glm::vec3 front = cam.rotation * glm::vec3(0, 0, -1);
            glm::vec3 right = cam.rotation * glm::vec3(1, 0, 0);
            glm::vec3 up = cam.rotation * glm::vec3(0, 1, 0);
            cam.position += move.x * right * moveSpeed * deltaTime;
            cam.position += move.y * front * moveSpeed * deltaTime;
            cam.position += vertical * up * moveSpeed * deltaTime;

            glm::mat4 rotation = glm::mat4_cast(cam.rotation);
            glm::mat4 translation = glm::translate(glm::mat4(1.0f), cam.position);
            cam.viewMatrix = glm::inverse(translation * rotation);
            cam.projectionMatrix = glm::perspectiveZO(cam.fov, cam.aspect, cam.near, cam.far);
        }
    }
};

entt::entity getActiveCamera(entt::registry& reg) {
    auto view = reg.view<Vapor::VirtualCameraComponent>();
    for (auto entity : view) {
        if (view.get<Vapor::VirtualCameraComponent>(entity).isActive) return entity;
    }
    return entt::null;
}

// Import a model file into the world; returns the root entity (entt::null on
// failure) and logs what arrived.
entt::entity importModel(entt::registry& registry, RenderScene& scene, const std::string& path,
                         const std::string& name) {
    Vapor::SceneBlueprint bp = AssetManager::loadModel(path);
    if (!bp.ok) {
        fmt::print(stderr, "GLTFViewer: failed to import '{}'\n", path);
        return entt::null;
    }
    for (const auto& material : bp.materials) material->useIBL = true;
    size_t verts = 0;
    for (const auto& mesh : bp.meshes)
        if (mesh) verts += mesh->vertices.size();
    fmt::print("{}: {} meshes, {} materials, {} verts\n", name, bp.meshes.size(), bp.materials.size(), verts);
    return Vapor::instantiate(registry, scene, bp, entt::null, name);
}

// Destroy a model's whole entity subtree. instantiate() links every entity to
// its root via TransformComponent.parent, so collect the transitive closure of
// entities parented (directly or indirectly) to `root`, then destroy them.
// (The model's geometry stays in the RenderScene's append-only pool — it just
// stops drawing, since draw() is driven by the surviving MeshRendererComponents.)
void destroyModel(entt::registry& reg, entt::entity root) {
    if (root == entt::null || !reg.valid(root)) return;
    std::unordered_set<entt::entity> kill{ root };
    for (bool grew = true; grew;) {
        grew = false;
        for (auto e : reg.view<Vapor::TransformComponent>()) {
            if (kill.count(e)) continue;
            const entt::entity p = reg.get<Vapor::TransformComponent>(e).parent;
            if (p != entt::null && kill.count(p)) {
                kill.insert(e);
                grew = true;
            }
        }
    }
    for (auto e : kill)
        if (reg.valid(e)) reg.destroy(e);
}

// Diagonal of the world bounds of everything that draws, for the far plane.
float worldExtent(entt::registry& reg) {
    Vapor::TransformSystem::update(reg);
    glm::vec3 lo(std::numeric_limits<float>::max()), hi(std::numeric_limits<float>::lowest());
    reg.view<Vapor::TransformComponent, Vapor::MeshRendererComponent>().each([&](auto& transform, auto& renderer) {
        for (const auto& mesh : renderer.meshes) {
            const glm::vec3 center = (mesh->localAABBMin + mesh->localAABBMax) * 0.5f;
            const glm::vec3 half = mesh->localAABBMax - center;
            const glm::mat3 m(transform.worldTransform);
            const glm::vec3 c = glm::vec3(transform.worldTransform * glm::vec4(center, 1.0f));
            const glm::vec3 h = glm::abs(m[0]) * half.x + glm::abs(m[1]) * half.y + glm::abs(m[2]) * half.z;
            lo = glm::min(lo, c - h);
            hi = glm::max(hi, c + h);
        }
    });
    return lo.x <= hi.x ? glm::length(hi - lo) : 0.0f;
}

}  // namespace

auto main(int argc, char* args[]) -> int {
    bool wantVulkan = false;
    bool meshlets = false, occlusion = false;
    glm::vec3 eye(3.0f, 2.5f, 5.0f);
    float yaw = 120.0f, pitch = 12.0f;  // back toward the origin, slightly down
    std::string openFirst, skyPath, screenshotPath;
    unsigned long long screenshotFrame = 60;
    for (int i = 1; i < argc; i++) {
        const std::string arg = args[i];
        const char* value = i + 1 < argc ? args[i + 1] : "";
        if (arg == "--vulkan") wantVulkan = true;
        else if (arg == "--meshlets") meshlets = true;
        else if (arg == "--occlusion") meshlets = occlusion = true;
        else if (arg == "--eye") i += std::sscanf(value, "%f,%f,%f", &eye.x, &eye.y, &eye.z) == 3;
        else if (arg == "--look") i += std::sscanf(value, "%f,%f", &yaw, &pitch) == 2;
        else if (arg == "--sky") skyPath = args[++i < argc ? i : argc - 1];
        else if (arg == "--screenshot") screenshotPath = args[++i < argc ? i : argc - 1];
        else if (arg == "--frames") i += std::sscanf(value, "%llu", &screenshotFrame) == 1;
        else if (arg[0] != '-') openFirst = arg;
    }

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fmt::print(stderr, "SDL could not initialize! Error: {}\n", SDL_GetError());
        return 1;
    }

    Uint32 winFlags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    GraphicsBackend gfxBackend;
    const char* winTitle;
#if defined(__APPLE__)
    if (wantVulkan) {
        winTitle = "GLTFViewer (Vulkan)";
        winFlags |= SDL_WINDOW_VULKAN;
        gfxBackend = GraphicsBackend::Vulkan;
    } else {
        winTitle = "GLTFViewer (Metal)";
        winFlags |= SDL_WINDOW_METAL;
        gfxBackend = GraphicsBackend::Metal;
    }
#else
    winTitle = "GLTFViewer (Vulkan)";
    winFlags |= SDL_WINDOW_VULKAN;
    gfxBackend = GraphicsBackend::Vulkan;
#endif

    auto window = SDL_CreateWindow(winTitle, 1280, 720, winFlags);
    if (!window) {
        fmt::print(stderr, "Failed to create SDL_Window: {}\n", SDL_GetError());
        return 1;
    }
    int windowWidth, windowHeight;
    SDL_GetWindowSize(window, &windowWidth, &windowHeight);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    auto engineCore = std::make_unique<Vapor::EngineCore>();
    engineCore->init();

    auto renderer = createRenderer(gfxBackend, window);
    if (!renderer) {
        fmt::print(stderr, "Failed to create renderer (backend unavailable?)\n");
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    if (meshlets && !renderer->setMeshletRendering(true, occlusion))
        fmt::print(stderr, "GLTFViewer: no mesh shader support here, drawing without --meshlets\n");

    if (!skyPath.empty()) renderer->loadHDRI(std::filesystem::absolute(skyPath).string());

    auto scene = std::make_shared<RenderScene>("gltfviewer");
    renderer->stage(scene);

    entt::registry registry;

    // ---- Model content -----------------------------------------------------
    // The model lives in one swappable slot driven by the ImGui picker below.
    // maxDepth=1 lists top-level models plus a sub-folder's entry file
    // (e.g. Sponza/Sponza.gltf) without descending into a model folder's parts.
    std::vector<std::string> models = FileSystem::instance().list("models", "gltf;glb", 1);
    if (!openFirst.empty()) models.insert(models.begin(), std::filesystem::absolute(openFirst).string());
    entt::entity modelRoot = entt::null;
    int currentIndex = -1;   // model currently on screen
    int selectedIndex = -1;  // set by the picker; applied before the next frame

    // Replace the on-screen model with models[idx]. A failed import leaves the
    // slot empty (no crash). Destroying the old subtree stops it drawing; its
    // geometry stays in the RenderScene's append-only pool.
    auto swapTo = [&](int idx) {
        if (idx < 0 || idx >= static_cast<int>(models.size())) return;
        if (modelRoot != entt::null) {
            destroyModel(registry, modelRoot);
            modelRoot = entt::null;
        }
        modelRoot = importModel(registry, *scene, models[idx], models[idx]);
        // A model that brings its own sun replaces the viewer's.
        const bool ownSun = registry.view<Vapor::DirectionalLightComponent>(
            entt::exclude<Vapor::SunComponent>).begin() != registry.view<Vapor::DirectionalLightComponent>(
            entt::exclude<Vapor::SunComponent>).end();
        for (auto sun : registry.view<Vapor::SunComponent>()) {
            if (ownSun) registry.emplace_or_replace<Vapor::InactiveComponent>(sun);
            else registry.remove<Vapor::InactiveComponent>(sun);
        }
        registry.view<Vapor::VirtualCameraComponent>().each(
            [&](auto& cam) { cam.far = glm::max(500.0f, worldExtent(registry)); });
        // importModel appended the new geometry to the staging lists; upload it.
        renderer->stage(scene);
        scene->stagedMeshes.clear();
        scene->stagedMeshTransforms.clear();
        currentIndex = idx;
        selectedIndex = idx;
    };
    if (models.empty())
        fmt::print("No models found under Res/models — run scripts/downloadGLTFSamples.sh.\n");

    // ---- Environment -------------------------------------------------------
    {
        auto sun = registry.create();
        registry.emplace<Vapor::NameComponent>(sun, Vapor::NameComponent { "Sun" });
        auto& dl = registry.emplace<Vapor::DirectionalLightComponent>(sun);
        dl.direction = glm::normalize(glm::vec3(0.4f, -1.0f, 0.3f));
        dl.color = glm::vec3(1.0f, 0.98f, 0.92f);
        dl.intensity = 8.0f;
        registry.emplace<Vapor::SunComponent>(sun);

        auto env = registry.create();
        registry.emplace<Vapor::NameComponent>(env, Vapor::NameComponent { "Environment" });
        registry.emplace<Vapor::SkyComponent>(env);
    }

    // Camera entity a few metres back from the origin, looking at the content.
    {
        auto camEntity = registry.create();
        registry.emplace<Vapor::NameComponent>(camEntity, Vapor::NameComponent { "Fly Camera" });
        auto& cam = registry.emplace<Vapor::VirtualCameraComponent>(camEntity);
        cam.isActive = true;
        cam.aspect = (windowHeight > 0) ? float(windowWidth) / float(windowHeight) : 1.0f;
        cam.position = eye;
        auto& fly = registry.emplace<Vapor::FlyCameraComponent>(camEntity);
        fly.moveSpeed = 4.0f;
        fly.rotateSpeed = 90.0f;
        fly.yaw = yaw;
        fly.pitch = pitch;
    }

    // Load the first model as the initial view (swapTo stages it); the ImGui
    // picker swaps thereafter. Nothing to draw yet if the list is empty.
    if (!models.empty()) {
        swapTo(0);
    } else {
        renderer->stage(scene);
        scene->stagedMeshes.clear();
        scene->stagedMeshTransforms.clear();
    }

    // Model picker — an ImGui list. Clicking an entry requests a swap that is
    // applied before the next frame (not from inside this callback, which runs
    // mid-frame during invokeImGuiCallback).
    renderer->setImGuiCallback([&] {
        ImGui::SetNextWindowPos(ImVec2(12, 12), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(300, 0), ImGuiCond_FirstUseEver);
        ImGui::Begin("Models");
        if (models.empty()) {
            ImGui::TextUnformatted("No models under Res/models");
        } else {
            for (int i = 0; i < static_cast<int>(models.size()); ++i)
                if (ImGui::Selectable(models[i].c_str(), i == currentIndex)) selectedIndex = i;
        }
        ImGui::End();
    });

    fmt::print("GLTFViewer loaded. WASD move, R/F up/down, IJKL look, LShift sprint, Esc quit.\n");

    auto& inputManager = engineCore->getInputManager();
    bool quit = false;
    Uint64 frame = 0;
    float time = SDL_GetTicks() / 1000.0f;

    while (!quit) {
        float currTime = SDL_GetTicks() / 1000.0f;
        float deltaTime = currTime - time;
        time = currTime;

        inputManager.update(deltaTime);

        SDL_Event e;
        while (SDL_PollEvent(&e) != 0) {
            ImGui_ImplSDL3_ProcessEvent(&e);
            inputManager.processEvent(e);
            switch (e.type) {
                case SDL_EVENT_QUIT:
                    quit = true;
                    break;
                case SDL_EVENT_KEY_DOWN:
                    if (e.key.scancode == SDL_SCANCODE_ESCAPE) quit = true;
                    break;
                case SDL_EVENT_WINDOW_RESIZED: {
                    windowWidth = e.window.data1;
                    windowHeight = e.window.data2;
                    auto camView = registry.view<Vapor::VirtualCameraComponent>();
                    camView.each([&](auto& cam) {
                        cam.aspect = (windowHeight > 0) ? float(windowWidth) / float(windowHeight) : 1.0f;
                    });
                    break;
                }
                default:
                    break;
            }
        }

        const auto& input = inputManager.getInputState();
        FlyCameraSystem::update(registry, input, deltaTime);

        engineCore->update(deltaTime);
        Vapor::TransformSystem::update(registry);
        Vapor::LightGatherSystem::update(registry, scene.get());
        Vapor::SkySystem::update(registry, renderer.get());

        entt::entity activeCam = getActiveCamera(registry);
        if (activeCam == entt::null) continue;
        const auto& cam = registry.get<Vapor::VirtualCameraComponent>(activeCam);
        Camera tempCamera;
        tempCamera.setEye(cam.position);
        tempCamera.setViewMatrix(cam.viewMatrix);
        tempCamera.setProjectionMatrix(cam.projectionMatrix);

        CameraRenderData camData;
        camData.proj = cam.projectionMatrix;
        camData.view = cam.viewMatrix;
        camData.invProj = glm::inverse(cam.projectionMatrix);
        camData.invView = glm::inverse(cam.viewMatrix);
        camData.nearPlane = cam.near;
        camData.farPlane = cam.far;
        camData.position = cam.position;

        // Apply a picker request from last frame's ImGui, before the frame opens.
        if (selectedIndex != currentIndex) swapTo(selectedIndex);

        renderer->beginFrame(camData);
        ImGui::NewFrame();
        if (screenshotPath.empty()) renderer->invokeImGuiCallback();
        const Uint64 drawStart = SDL_GetTicksNS();
        renderer->draw(registry, scene, tempCamera);
        const double drawMs = double(SDL_GetTicksNS() - drawStart) * 1e-6;
        ImGui::Render();
        renderer->endFrame();

        if (++frame == screenshotFrame && !screenshotPath.empty()) {
            renderer->readPixelsAsync([&, drawMs](const GpuImageData& img) {
                std::vector<uint8_t> rgba = img.data;  // the swapchain is BGRA
                for (size_t i = 0; i < rgba.size(); i += 4) std::swap(rgba[i], rgba[i + 2]);
                stbi_write_png(screenshotPath.c_str(), img.width, img.height, 4, rgba.data(), img.width * 4);
                fmt::print("{}: {}x{}, draw() {:.2f} ms on the CPU\n", screenshotPath, img.width, img.height, drawMs);
                quit = true;
            });
        }
    }

    engineCore->shutdown();
    renderer->shutdown();
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
