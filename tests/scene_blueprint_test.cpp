#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include "Vapor/asset_manager.hpp"
#include "Vapor/components.hpp"
#include "Vapor/fsm.hpp"
#include "Vapor/render_scene.hpp"
#include "Vapor/scene_blueprint.hpp"

using Catch::Approx;
using namespace Vapor;

// ── parseSceneBlueprint ─────────────────────────────────────────────────────

TEST_CASE("parse flattens nested children into parent indices", "[scene_blueprint]") {
    const char* json = R"({
        "name": "test",
        "entities": [
            { "name": "A", "position": [1, 2, 3],
              "children": [
                { "name": "B", "scale": [2, 2, 2],
                  "children": [ { "name": "C" } ] },
                { "name": "D" }
              ] },
            { "name": "E" }
        ]
    })";
    SceneBlueprint bp = parseSceneBlueprint(json);
    REQUIRE(bp.ok);
    REQUIRE(bp.name == "test");
    REQUIRE(bp.entities.size() == 5);

    // DFS order: A, B, C, D, E — parents always precede children.
    CHECK(bp.entities[0].name == "A");
    CHECK(bp.entities[0].parent == -1);
    CHECK(bp.entities[1].name == "B");
    CHECK(bp.entities[1].parent == 0);
    CHECK(bp.entities[2].name == "C");
    CHECK(bp.entities[2].parent == 1);
    CHECK(bp.entities[3].name == "D");
    CHECK(bp.entities[3].parent == 0);
    CHECK(bp.entities[4].name == "E");
    CHECK(bp.entities[4].parent == -1);

    CHECK(bp.entities[0].position.x == Approx(1.0f));
    CHECK(bp.entities[0].position.z == Approx(3.0f));
    CHECK(bp.entities[1].scale.x == Approx(2.0f));
}

TEST_CASE("parse reads lights, sources and rotations", "[scene_blueprint]") {
    const char* json = R"({
        "entities": [
            { "name": "Sun",
              "rotationEuler": [-45, 30, 0],
              "light": { "type": "directional", "color": [1, 0.9, 0.8], "intensity": 3 } },
            { "name": "Lamp",
              "light": { "type": "spot", "range": 8, "innerConeDeg": 15, "outerConeDeg": 35 } },
            { "name": "Helmet", "source": "models/helmet.glb" },
            { "name": "Door", "prefab": "prefabs/door.json" }
        ]
    })";
    SceneBlueprint bp = parseSceneBlueprint(json, "hint");
    REQUIRE(bp.ok);
    REQUIRE(bp.lights.size() == 2);

    CHECK(bp.lights[0].type == LightBlueprint::Type::Directional);
    CHECK(bp.lights[0].intensity == Approx(3.0f));
    CHECK(bp.lights[0].color.g == Approx(0.9f));
    REQUIRE(bp.entities[0].lights.size() == 1);
    CHECK(bp.entities[0].lights[0] == 0);
    // rotationEuler produced a non-identity quaternion
    CHECK(std::abs(bp.entities[0].rotation.w) < 0.999f);

    CHECK(bp.lights[1].type == LightBlueprint::Type::Spot);
    CHECK(bp.lights[1].range == Approx(8.0f));
    CHECK(bp.lights[1].innerConeAngle == Approx(glm::radians(15.0f)));
    CHECK(bp.lights[1].outerConeAngle == Approx(glm::radians(35.0f)));

    CHECK(bp.entities[2].source == "models/helmet.glb");
    CHECK(bp.entities[3].prefab == "prefabs/door.json");
}

TEST_CASE("parse rejects malformed JSON", "[scene_blueprint]") {
    CHECK_FALSE(parseSceneBlueprint("{ not json").ok);
    CHECK_FALSE(parseSceneBlueprint("[1, 2, 3]").ok);
}

// ── appendBlueprint ─────────────────────────────────────────────────────────

static std::shared_ptr<Mesh> makeMesh() {
    auto mesh = std::make_shared<Mesh>();
    mesh->vertices.resize(3);
    mesh->indices = { 0, 1, 2 };
    mesh->vertexCount = 3;
    mesh->indexCount = 3;
    return mesh;
}

TEST_CASE("appendBlueprint rebases entity, mesh and light indices", "[scene_blueprint]") {
    SceneBlueprint dst = parseSceneBlueprint(R"({ "entities": [ { "name": "Mount" } ] })");
    dst.meshes.push_back(makeMesh());
    dst.lights.push_back(LightBlueprint{});

    SceneBlueprint sub;
    sub.ok = true;
    sub.meshes.push_back(makeMesh());
    sub.lights.push_back(LightBlueprint{ .type = LightBlueprint::Type::Spot });
    EntityBlueprint root;
    root.name = "SubRoot";
    root.meshes = { 0 };
    root.lights = { 0 };
    sub.entities.push_back(root);
    EntityBlueprint child;
    child.name = "SubChild";
    child.parent = 0;
    sub.entities.push_back(child);
    sub.sources.push_back("sub.gltf");

    appendBlueprint(dst, std::move(sub), 0);

    REQUIRE(dst.entities.size() == 3);
    CHECK(dst.entities[1].name == "SubRoot");
    CHECK(dst.entities[1].parent == 0);          // sub top-level -> mount point
    CHECK(dst.entities[1].meshes[0] == 1);       // rebased past dst's existing mesh
    CHECK(dst.entities[1].lights[0] == 1);       // rebased past dst's existing light
    CHECK(dst.entities[2].name == "SubChild");
    CHECK(dst.entities[2].parent == 1);          // internal parent rebased
    REQUIRE(dst.meshes.size() == 2);
    REQUIRE(dst.lights.size() == 2);
    CHECK(dst.lights[1].type == LightBlueprint::Type::Spot);
    REQUIRE(dst.sources.size() == 1);
}

// ── decomposeTransform ──────────────────────────────────────────────────────

TEST_CASE("decomposeTransform round-trips TRS", "[scene_blueprint]") {
    const glm::vec3 pos(1.0f, -2.0f, 3.0f);
    const glm::quat rot = glm::angleAxis(glm::radians(40.0f), glm::normalize(glm::vec3(0.3f, 1.0f, 0.2f)));
    const glm::vec3 scl(2.0f, 0.5f, 3.0f);
    glm::mat4 m = glm::translate(glm::mat4(1.0f), pos) * glm::mat4_cast(rot) * glm::scale(glm::mat4(1.0f), scl);

    glm::vec3 outPos, outScl;
    glm::quat outRot;
    decomposeTransform(m, outPos, outRot, outScl);

    CHECK(outPos.x == Approx(pos.x));
    CHECK(outPos.y == Approx(pos.y));
    CHECK(outPos.z == Approx(pos.z));
    CHECK(outScl.x == Approx(scl.x));
    CHECK(outScl.y == Approx(scl.y));
    CHECK(outScl.z == Approx(scl.z));
    // Quaternion sign is ambiguous; compare via the dot product.
    CHECK(std::abs(glm::dot(outRot, rot)) == Approx(1.0f).margin(1e-4));
}

// ── instantiate ─────────────────────────────────────────────────────────────

TEST_CASE("instantiate builds parented entities and stages meshes once", "[scene_blueprint]") {
    SceneBlueprint bp = parseSceneBlueprint(R"({
        "name": "inst",
        "entities": [
            { "name": "Root", "position": [0, 5, 0],
              "children": [ { "name": "Child" } ] },
            { "name": "Sun", "light": { "type": "point", "range": 7 } }
        ]
    })");
    REQUIRE(bp.ok);
    bp.meshes.push_back(makeMesh());
    bp.entities[1].meshes = { 0 };// Child renders the mesh

    entt::registry registry;
    RenderScene scene("test");
    std::vector<entt::entity> created;
    const entt::entity root = instantiate(registry, scene, bp, entt::null, "Mounted", &created);

    // Extra parens: entt's operator!=(Entity, null_t) and Catch2's decomposer
    // templates are otherwise ambiguous — evaluate to bool before Catch sees it.
    REQUIRE((root != entt::null));
    REQUIRE(created.size() == 4);// root + 3 blueprint entities
    CHECK(registry.get<NameComponent>(root).name == "Mounted");

    const entt::entity eRoot = created[1];
    const entt::entity eChild = created[2];
    const entt::entity eSun = created[3];
    CHECK(registry.get<TransformComponent>(eRoot).parent == root);
    CHECK(registry.get<TransformComponent>(eRoot).position.y == Approx(5.0f));
    CHECK(registry.get<TransformComponent>(eChild).parent == eRoot);
    CHECK(registry.get<TransformComponent>(eSun).parent == root);

    REQUIRE(registry.all_of<MeshRendererComponent>(eChild));
    CHECK(registry.get<MeshRendererComponent>(eChild).meshes.size() == 1);
    REQUIRE(registry.all_of<PointLightComponent>(eSun));
    CHECK(registry.get<PointLightComponent>(eSun).radius == Approx(7.0f));

    // Geometry staged exactly once; a second instantiation shares it.
    CHECK(scene.stagedMeshes.size() == 1);
    instantiate(registry, scene, bp);
    CHECK(scene.stagedMeshes.size() == 1);
}

TEST_CASE("instantiate on a bad blueprint is a null no-op", "[scene_blueprint]") {
    entt::registry registry;
    RenderScene scene("test");
    SceneBlueprint bad;// ok == false
    CHECK((instantiate(registry, scene, bad) == entt::null));
    CHECK(registry.storage<entt::entity>().empty());
}

// ── Blueprint serialization + scene cook (P3) ───────────────────────────────

#include "Vapor/asset_serializer.hpp"
#include "Vapor/file_system.hpp"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

TEST_CASE("blueprint body round-trips through cereal", "[scene_blueprint][cook]") {
    SceneBlueprint bp = parseSceneBlueprint(R"({
        "name": "roundtrip",
        "entities": [
            { "name": "A", "position": [1, 2, 3],
              "light": { "type": "spot", "range": 6, "innerConeDeg": 10, "outerConeDeg": 20 },
              "children": [ { "name": "B", "scale": [2, 2, 2] } ] }
        ]
    })");
    REQUIRE(bp.ok);
    auto image = std::make_shared<Image>(Image{
        .uri = "img", .width = 2, .height = 2, .channelCount = 4, .byteArray = std::vector<Uint8>(16, 128) });
    auto material = std::make_shared<Material>();
    material->name = "mat";
    material->albedoMap = image;
    auto mesh = makeMesh();
    mesh->material = material;
    bp.images.push_back(image);
    bp.materials.push_back(material);
    bp.meshes.push_back(mesh);
    bp.entities[1].meshes = { 0 };
    bp.sources.push_back("models/x.glb");

    std::stringstream stream(std::ios::in | std::ios::out | std::ios::binary);
    {
        cereal::BinaryOutputArchive out(stream);
        AssetSerializer::serializeBlueprint(out, bp);
    }
    stream.seekg(0);
    SceneBlueprint back;
    {
        cereal::BinaryInputArchive in(stream);
        back = AssetSerializer::deserializeBlueprint(in);
    }

    REQUIRE(back.ok);
    CHECK(back.name == "roundtrip");
    REQUIRE(back.entities.size() == 2);
    CHECK(back.entities[0].name == "A");
    CHECK(back.entities[1].parent == 0);
    CHECK(back.entities[1].meshes == std::vector<int>{ 0 });
    REQUIRE(back.lights.size() == 1);
    CHECK(back.lights[0].type == LightBlueprint::Type::Spot);
    CHECK(back.lights[0].innerConeAngle == Approx(glm::radians(10.0f)));
    REQUIRE(back.meshes.size() == 1);
    CHECK(back.meshes[0]->vertices.size() == 3);
    REQUIRE(back.meshes[0]->material);
    CHECK(back.meshes[0]->material->name == "mat");
    REQUIRE(back.meshes[0]->material->albedoMap);
    CHECK(back.meshes[0]->material->albedoMap->width == 2);
    CHECK(back.sources == std::vector<std::string>{ "models/x.glb" });
}

TEST_CASE("scene cook is written, replayed and invalidated by edits", "[scene_blueprint][cook]") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "vapor_cook_test";
    fs::create_directories(dir);
    FileSystem::instance().addSearchPath(dir.string(), -100);

    const fs::path jsonPath = dir / "cooked.json";
    const fs::path vscenePath = dir / "cooked.vscene";
    auto writeScene = [&](const char* body) {
        std::ofstream f(jsonPath, std::ios::trunc);
        f << body;
    };

    writeScene(R"({ "name": "v1", "entities": [ { "name": "One" } ] })");
    SceneBlueprint first = loadSceneBlueprint("cooked.json");
    REQUIRE(first.ok);
    CHECK(first.name == "v1");
    CHECK(fs::exists(vscenePath));// cook written beside the JSON

    // Second load replays the cook and must match.
    SceneBlueprint replay = loadSceneBlueprint("cooked.json");
    REQUIRE(replay.ok);
    CHECK(replay.name == "v1");
    CHECK(replay.entities.size() == first.entities.size());

    // Editing the JSON changes the hash -> the stale cook must NOT be replayed.
    writeScene(R"({ "name": "v2", "entities": [ { "name": "One" }, { "name": "Two" } ] })");
    SceneBlueprint recooked = loadSceneBlueprint("cooked.json");
    REQUIRE(recooked.ok);
    CHECK(recooked.name == "v2");
    CHECK(recooked.entities.size() == 2);

    FileSystem::instance().removeSearchPath(dir.string());
    fs::remove_all(dir);
}

// ── Components blob + material schema ───────────────────────────────────────

TEST_CASE("parse stores the components blob and material declarations", "[scene_blueprint][components]") {
    SceneBlueprint bp = parseSceneBlueprint(R"({
        "materials": [
            { "name": "walnut",
              "baseColorFactor": [1, 0.9, 0.8, 1],
              "roughnessFactor": 0.7,
              "albedoMap": "textures/walnut_albedo.png",
              "normalMap": "textures/walnut_normal.png" }
        ],
        "entities": [
            { "name": "Env",
              "components": { "sun": {}, "timeOfDay": { "timeOfDay": 18.5, "paused": true } } }
        ]
    })");
    REQUIRE(bp.ok);

    REQUIRE(bp.materials.size() == 1);
    CHECK(bp.materials[0]->name == "walnut");
    CHECK(bp.materials[0]->roughnessFactor == Approx(0.7f));
    CHECK(bp.materials[0]->baseColorFactor.g == Approx(0.9f));
    // Texture paths become uri-only Image stubs (pixels load in loadSceneBlueprint).
    REQUIRE(bp.materials[0]->albedoMap);
    CHECK(bp.materials[0]->albedoMap->uri == "textures/walnut_albedo.png");
    CHECK(bp.materials[0]->albedoMap->byteArray.empty());
    CHECK(bp.images.size() == 2);

    REQUIRE_FALSE(bp.entities[0].componentsJson.empty());
}

#ifdef VAPOR_HAS_BOOST_PFR
TEST_CASE("instantiate applies registry components from the blob", "[scene_blueprint][components]") {
    SceneBlueprint bp = parseSceneBlueprint(R"({
        "name": "comp",
        "entities": [
            { "name": "Env",
              "components": {
                  "sun": {},
                  "pointLight": { "color": [1, 0.5, 0.25], "intensity": 4, "radius": 9 },
                  "timeOfDay": { "timeOfDay": 18.5, "paused": true },
                  "noSuchComponent": {}
              } }
        ]
    })");
    REQUIRE(bp.ok);

    entt::registry registry;
    RenderScene scene("test");
    std::vector<entt::entity> created;
    instantiate(registry, scene, bp, entt::null, "", &created);
    REQUIRE(created.size() == 2);
    const entt::entity env = created[1];

    CHECK(registry.all_of<SunComponent>(env));
    REQUIRE(registry.all_of<PointLightComponent>(env));
    CHECK(registry.get<PointLightComponent>(env).intensity == Approx(4.0f));
    CHECK(registry.get<PointLightComponent>(env).radius == Approx(9.0f));
    CHECK(registry.get<PointLightComponent>(env).color.b == Approx(0.25f));
    REQUIRE(registry.all_of<TimeOfDayComponent>(env));
    CHECK(registry.get<TimeOfDayComponent>(env).timeOfDay == Approx(18.5f));
    CHECK(registry.get<TimeOfDayComponent>(env).paused);
    // "noSuchComponent" only logs — the rest of the blob still applies.
}
#endif// VAPOR_HAS_BOOST_PFR

// ── Primitives, entity references, physics data, FSM ────────────────────────

TEST_CASE("primitive entities build and stage MeshBuilder geometry", "[scene_blueprint]") {
    SceneBlueprint bp = parseSceneBlueprint(R"({
        "materials": [ { "name": "Crate", "roughnessFactor": 0.8 } ],
        "entities": [
            { "name": "Box", "primitive": { "shape": "cube", "size": 2.0, "material": "Crate" } }
        ]
    })");
    REQUIRE(bp.ok);
    REQUIRE(bp.entities.size() == 1);
    CHECK(bp.entities[0].primitive.shape == PrimitiveBlueprint::Shape::Cube);
    CHECK(bp.entities[0].primitive.size == Catch::Approx(2.0f));
    REQUIRE(bp.entities[0].primitive.material == 0);

    entt::registry registry;
    RenderScene scene("prim");
    std::vector<entt::entity> created;
    instantiate(registry, scene, bp, entt::null, "", &created);
    REQUIRE(created.size() == 2);// root + Box
    const entt::entity box = created[1];
    REQUIRE(registry.all_of<MeshRendererComponent>(box));
    const auto& mrc = registry.get<MeshRendererComponent>(box);
    REQUIRE(mrc.meshes.size() == 1);
    CHECK(mrc.meshes[0]->material == bp.materials[0]);
    CHECK(scene.stagedMeshes.size() == 1);// primitive staged into the pool
}

TEST_CASE("material extensions parse type/clearcoat/useIBL", "[scene_blueprint]") {
    SceneBlueprint bp = parseSceneBlueprint(R"({
        "materials": [ { "name": "Film", "type": "iridescent", "clearcoat": 0.9, "clearcoatGloss": 0.45, "useIBL": false } ],
        "entities": []
    })");
    REQUIRE(bp.ok);
    REQUIRE(bp.materials.size() == 1);
    CHECK(bp.materials[0]->materialType == MaterialType::Iridescent);
    CHECK(bp.materials[0]->clearcoat == Catch::Approx(0.9f));
    CHECK(bp.materials[0]->clearcoatGloss == Catch::Approx(0.45f));
    CHECK_FALSE(bp.materials[0]->useIBL);
}

#ifdef VAPOR_HAS_BOOST_PFR
TEST_CASE("entt::entity fields resolve entity-name references", "[scene_blueprint]") {
    // followCamera.target is an entt::entity authored as the target's name.
    // "Chaser" is declared BEFORE "Cube 1" — the deferred component pass makes
    // forward references work.
    SceneBlueprint bp = parseSceneBlueprint(R"({
        "entities": [
            { "name": "Chaser", "components": { "followCamera": { "target": "Cube 1", "offset": [0, 2, 5] } } },
            { "name": "Cube 1" }
        ]
    })");
    REQUIRE(bp.ok);

    entt::registry registry;
    RenderScene scene("refs");
    std::vector<entt::entity> created;
    instantiate(registry, scene, bp, entt::null, "", &created);
    REQUIRE(created.size() == 3);// root + 2
    const entt::entity chaser = created[1];
    const entt::entity cube = created[2];
    REQUIRE(registry.all_of<FollowCameraComponent>(chaser));
    CHECK((registry.get<FollowCameraComponent>(chaser).target == cube));
    CHECK(registry.get<FollowCameraComponent>(chaser).offset.z == Catch::Approx(5.0f));
}
#endif

TEST_CASE("rigidbody applier maps motion type strings; body stays invalid", "[scene_blueprint]") {
    SceneBlueprint bp = parseSceneBlueprint(R"({
        "entities": [
            { "name": "Rock", "components": {
                "rigidbody": { "motionType": "static" },
                "boxCollider": { "halfSize": [3, 0.5, 3] } } }
        ]
    })");
    REQUIRE(bp.ok);
    entt::registry registry;
    RenderScene scene("phys");
    std::vector<entt::entity> created;
    instantiate(registry, scene, bp, entt::null, "", &created);
    const entt::entity rock = created[1];
    REQUIRE(registry.all_of<RigidbodyComponent>(rock));
    CHECK(registry.get<RigidbodyComponent>(rock).motionType == BodyMotionType::Static);
    // Data-only: no live Jolt body — the app's body-create system owns that.
    CHECK_FALSE(registry.get<RigidbodyComponent>(rock).body.valid());
#ifdef VAPOR_HAS_BOOST_PFR
    REQUIRE(registry.all_of<BoxColliderComponent>(rock));
    CHECK(registry.get<BoxColliderComponent>(rock).halfSize.x == Catch::Approx(3.0f));
#endif
}

TEST_CASE("fsm applier builds a definition by state name", "[scene_blueprint]") {
    SceneBlueprint bp = parseSceneBlueprint(R"({
        "entities": [
            { "name": "Machine", "components": { "fsm": {
                "states": ["Idle", "Showing", "Visible"],
                "initial": "Idle",
                "transitions": [
                    { "from": "Idle", "to": "Showing", "event": "Show", "minTime": 0.2 }
                ],
                "timed": [ { "from": "Showing", "to": "Visible", "duration": 0.3 } ]
            } } }
        ]
    })");
    REQUIRE(bp.ok);
    entt::registry registry;
    RenderScene scene("fsm");
    std::vector<entt::entity> created;
    instantiate(registry, scene, bp, entt::null, "", &created);
    const entt::entity machine = created[1];
    REQUIRE(registry.all_of<FSMDefinition>(machine));
    const auto& def = registry.get<FSMDefinition>(machine);
    REQUIRE(def.stateNames.size() == 3);
    CHECK(def.initialState == 0);
    REQUIRE(def.eventTransitions.size() == 1);
    CHECK(def.eventTransitions[0].fromState == 0);
    CHECK(def.eventTransitions[0].toState == 1);
    CHECK(def.eventTransitions[0].triggerEvent == "Show");
    CHECK(def.eventTransitions[0].minStateTime == Catch::Approx(0.2f));
    REQUIRE(def.timedTransitions.size() == 1);
    CHECK(def.timedTransitions[0].duration == Catch::Approx(0.3f));
    CHECK(registry.all_of<FSMEventQueue>(machine));
    // FSMInitSystem owns state seeding (and the initial enter event).
    CHECK_FALSE(registry.all_of<FSMStateComponent>(machine));
}

TEST_CASE("blueprint cook round-trips primitives (format v3)", "[scene_blueprint]") {
    SceneBlueprint bp = parseSceneBlueprint(R"({
        "materials": [ { "name": "M" } ],
        "entities": [ { "name": "Box", "primitive": { "shape": "capsule", "size": 0.4, "height": 1.8, "material": "M" } } ]
    })");
    REQUIRE(bp.ok);

    std::string path = "test_prim_cook.bin";
    {
        std::ofstream out(path, std::ios::binary);
        cereal::BinaryOutputArchive archive(out);
        AssetSerializer::serializeBlueprint(archive, bp);
    }
    SceneBlueprint back;
    {
        std::ifstream in(path, std::ios::binary);
        cereal::BinaryInputArchive archive(in);
        back = AssetSerializer::deserializeBlueprint(archive);
    }
    std::remove(path.c_str());
    REQUIRE(back.ok);
    REQUIRE(back.entities.size() == 1);
    CHECK(back.entities[0].primitive.shape == PrimitiveBlueprint::Shape::Capsule);
    CHECK(back.entities[0].primitive.size == Catch::Approx(0.4f));
    CHECK(back.entities[0].primitive.height == Catch::Approx(1.8f));
    CHECK(back.entities[0].primitive.material == 0);
}

// ── glTF import ─────────────────────────────────────────────────────────────

TEST_CASE("glTF COLOR_0 and doubleSided reach the mesh and material", "[scene_blueprint][gltf]") {
    namespace fs = std::filesystem;
    const fs::path file = fs::temp_directory_path() / "vapor_vertex_color_test.gltf";
    std::ofstream(file) << R"({
        "asset": { "version": "2.0" }, "scene": 0, "scenes": [ { "nodes": [0] } ], "nodes": [ { "mesh": 0 } ],
        "meshes": [ { "primitives": [ {
            "attributes": { "POSITION": 0, "COLOR_0": 1 }, "indices": 2, "material": 0 } ] } ],
        "materials": [ { "doubleSided": true } ],
        "accessors": [
            { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0,0,0], "max": [1,1,0] },
            { "bufferView": 1, "componentType": 5121, "normalized": true, "count": 3, "type": "VEC4" },
            { "bufferView": 2, "componentType": 5123, "count": 3, "type": "SCALAR" } ],
        "bufferViews": [
            { "buffer": 0, "byteOffset": 0, "byteLength": 36 },
            { "buffer": 0, "byteOffset": 36, "byteLength": 12 },
            { "buffer": 0, "byteOffset": 48, "byteLength": 6 } ],
        "buffers": [ { "byteLength": 56, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA/wAz/wD/AP8AAP+AAAABAAIAAAA=" } ]
    })";

    SceneBlueprint bp = AssetManager::loadModel(file.string());
    fs::remove(file);
    REQUIRE(bp.ok);
    REQUIRE(bp.meshes.size() == 1);
    REQUIRE(bp.meshes[0]->vertices.size() == 3);
    // RGBA8, red in the low byte.
    CHECK(bp.meshes[0]->vertices[0].color == 0xFF3300FFu);
    CHECK(bp.meshes[0]->vertices[1].color == 0xFF00FF00u);
    CHECK(bp.meshes[0]->vertices[2].color == 0x80FF0000u);
    REQUIRE(bp.meshes[0]->material);
    CHECK(bp.meshes[0]->material->doubleSided);
}
