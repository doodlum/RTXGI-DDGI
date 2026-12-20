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

#include <dxcapi.h>
#if defined(__MINGW32__)
// MinGW-w64's __uuidof needs the GUIDs declared its own way.
__CRT_UUID_DECL(IDxcBlob, 0x8BA5FB08, 0x5195, 0x40e2, 0xAC, 0x58, 0x0D, 0x98, 0x9C, 0x3A, 0x01, 0x02)
__CRT_UUID_DECL(IDxcBlobUtf8, 0x3DA636C9, 0xBA71, 0x4024, 0xA3, 0x01, 0x30, 0xCB, 0xF1, 0x25, 0x30, 0x5B)
__CRT_UUID_DECL(IDxcUtils, 0x4605C4CB, 0x2019, 0x492A, 0xAD, 0xA4, 0x65, 0xF2, 0x0B, 0xB7, 0xD6, 0x7F)
__CRT_UUID_DECL(IDxcResult, 0x58346CDA, 0xDDE7, 0x4497, 0x94, 0x61, 0x6F, 0x87, 0xAF, 0x5E, 0x06, 0x59)
__CRT_UUID_DECL(IDxcCompiler3, 0x228B4687, 0x5A6A, 0x4730, 0x90, 0x0C, 0x97, 0x02, 0xB2, 0x20, 0x3F, 0x54)
#endif

namespace Shaders
{
    struct ShaderCompiler
    {
    #if _WIN32
        HINSTANCE             dll = nullptr;
    #elif __linux__
        void*                 dll = nullptr;
    #endif
        IDxcUtils*            utils = nullptr;
        IDxcCompiler3*        compiler = nullptr;
        IDxcIncludeHandler*   includes = nullptr;

        DxcCreateInstanceProc DxcCreateInstance = nullptr;
        Configs::Shaders      config = {};

        std::string           root = "";
        std::string           rtxgi = "";
    };

    struct ShaderProgram
    {
        std::wstring               filepath = L"";
        std::wstring               targetProfile = L"lib_6_6";
        std::wstring               entryPoint = L"";
        std::wstring               exportName = L"";
        std::wstring               includePath = L"";
        std::vector<LPCWSTR>       arguments;
        std::vector<std::wstring*> defineStrs;
        std::vector<DxcDefine>     defines;

        IDxcBlob*                  bytecode = nullptr;
        IDxcBlobWide*              shaderName = nullptr;

        void Release()
        {
            for (size_t defineIndex = 0; defineIndex < defineStrs.size(); defineIndex++)
            {
                SAFE_DELETE(defineStrs[defineIndex]);
            }
            defineStrs.clear();
            defines.clear();
            arguments.clear();
            SAFE_RELEASE(bytecode);
            SAFE_RELEASE(shaderName);
        }
    };

    struct ShaderPipeline
    {
        ShaderProgram vs;
        ShaderProgram ps;
        uint32_t numStages() const { return 2; };

        void Release()
        {
            vs.Release();
            ps.Release();
        }
    };

    struct ShaderRTHitGroup
    {
        ShaderProgram chs;
        ShaderProgram ahs;
        ShaderProgram is;
        LPCWSTR exportName = L"";

        bool hasCHS() const { return (chs.bytecode != nullptr); }
        bool hasAHS() const { return (ahs.bytecode != nullptr); }
        bool hasIS() const { return (is.bytecode != nullptr); }
        uint32_t numStages() const { return (hasCHS() + hasAHS() + hasIS()); }
        uint32_t numSubobjects() const { return (1 + numStages()); }

        void Release()
        {
            chs.Release();
            ahs.Release();
            is.Release();
        }
    };

    struct ShaderRTPipeline
    {
        uint32_t payloadSizeInBytes = 0;

        ShaderProgram rgs;
        ShaderProgram miss;
        std::vector<ShaderRTHitGroup> hitGroups;

        void Release()
        {
            rgs.Release();
            miss.Release();
            for (uint32_t hitGroupIndex = 0; hitGroupIndex < static_cast<uint32_t>(hitGroups.size()); hitGroupIndex++)
            {
                hitGroups[hitGroupIndex].Release();
            }
            hitGroups.clear();
        }
    };

    bool Initialize(const Configs::Config& config, ShaderCompiler& compiler);
    void AddDefine(ShaderProgram& shader, std::wstring name, std::wstring value);
    bool Compile(ShaderCompiler& compiler, ShaderProgram& shader, bool warningsAsErrors = true);
    void Cleanup(ShaderCompiler& compiler);
}
