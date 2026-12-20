/*
* Copyright (c) 2019-2023, NVIDIA CORPORATION.  All rights reserved.
*
* NVIDIA CORPORATION and its licensors retain all intellectual property
* and proprietary rights in and to this software, related documentation
* and any modifications thereto.  Any use, reproduction, disclosure or
* distribution of this software and related documentation without an express
* license agreement from NVIDIA CORPORATION is strictly prohibited.
*/
#pragma once

#include "Common.h"
#include "Configs.h"
#include "Textures.h"

#include "graphics/Types.h"

namespace Scenes
{

    struct MeshPrimitive
    {
        int                           index = -1;
        int                           material = -1;
        bool                          opaque = true;
        bool                          doubleSided = false;
        uint32_t                      vertexByteOffset = 0;
        uint32_t                      indexByteOffset = 0;
        rtxgi::AABB                   boundingBox; // not instanced transformed
        std::vector<Graphics::Vertex> vertices;
        std::vector<uint32_t>         indices;
    };

    struct Mesh
    {
        int index = -1;
        std::string name = "";
        uint32_t numIndices = 0;
        uint32_t numVertices = 0;
        rtxgi::AABB boundingBox; // not instance transformed
        std::vector<MeshPrimitive> primitives;
    };

    struct MeshInstance
    {
        std::string name = "";
        int meshIndex = -1;
        bool dynamic = false;    // moves: its transform changes at run time (Scenes::Animate)
        float motionCenter[3] = {};
        float motionTravel[3] = {};
        float motionPeriod = 0.f; // frames
        float motionRest = 0.f;   // frames at rest after each stretch of moving (0: never rests)
        // Run time state, as a game's would be (Scenes::Animate, Scenes::Stream):
        bool present = true;      // loaded: traced. A streamed out instance is not.
        bool moving = false;      // its transform is changing: traced as an instance. One at rest is merged with its neighbours.
        uint32_t version = 0;     // counts its changes of transform or state while not moving
        rtxgi::AABB boundingBox; // instance transformed
        float transform[3][4] =
        {
            1.f, 0.f, 0.f, 0.f,
            0.f, 1.f, 0.f, 0.f,
            0.f, 0.f, 1.f, 0.f
        };
    };

    struct Material
    {
        std::string name = "";
        Graphics::Material data;

        const Graphics::Material* GetGPUData() const { return &this->data; }
        static const uint32_t GetGPUDataSize() { return static_cast<uint32_t>(sizeof(Graphics::Material)); }
    };

    struct Light
    {
        std::string name = "";
        ELightType type;
        bool dirty = false;
        Graphics::Light data;

        const Graphics::Light* GetGPUData() const { return &this->data; }
        static const uint32_t GetGPUDataSize() { return static_cast<uint32_t>(sizeof(Graphics::Light)); }
    };

    struct Camera
    {
        std::string name = "";
        float yaw = 0.f;
        float pitch = 0.f;
        Graphics::Camera data;

        const Graphics::Camera* GetGPUData() const { return &this->data; }
        static const uint32_t GetGPUDataSize() { return static_cast<uint32_t>(sizeof(Graphics::Camera)); }
    };

    struct SceneNode
    {
        int  instance = -1;
        int  camera = -1;
        bool hasMatrix = false;
        DirectX::XMFLOAT3 translation = DirectX::XMFLOAT3(0.f, 0.f, 0.f);
        DirectX::XMFLOAT4 rotation = DirectX::XMFLOAT4(0.f, 0.f, 0.f, 1.f);
        DirectX::XMFLOAT3 scale = DirectX::XMFLOAT3(1.f, 1.f, 1.f);
        DirectX::XMMATRIX matrix = DirectX::XMMatrixIdentity();

        std::vector<int> children;
    };

    struct Scene
    {
        std::string name = "";
        uint32_t activeCamera = 0;
        uint32_t numOriginalInstances = 0; // the scene file's own; tile copies and scattered objects follow
        uint32_t staticEpoch = 0; // counts the changes to the set of instances at rest (who is in it, and where)
        uint32_t numMeshPrimitives = 0;
        uint32_t numTriangles = 0;
        uint32_t hasDirectionalLight = 0;
        uint32_t numPointLights = 0;
        uint32_t numSpotLights = 0;
        uint32_t firstPointLight = 0;
        uint32_t firstSpotLight = 0;

        rtxgi::AABB boundingBox;

        std::vector<int> rootNodes;
        std::vector<SceneNode> nodes;
        std::vector<Camera> cameras;
        std::vector<Light> lights;
        std::vector<MeshInstance> instances;
        std::vector<Mesh> meshes;
        std::vector<Material> materials;
        std::vector<Textures::Texture> textures;

        Camera& GetActiveCamera() { return cameras[activeCamera]; }
        const Camera& GetActiveCamera() const { return cameras[activeCamera]; }
    };

    bool Initialize(const Configs::Config& config, Scene& scene, std::ofstream& log);
    void Traverse(size_t nodeIndex, DirectX::XMMATRIX transform, Scene& scene);
    void UpdateCamera(Camera& camera);
    bool Animate(Scene& scene, uint32_t frame); // moves the dynamic instances; true when any moved
    void Stream(Scene& scene, const float camera[3], float radius, size_t originals); // instances past the radius are streamed out
    void Cleanup(Scene& scene);

}
