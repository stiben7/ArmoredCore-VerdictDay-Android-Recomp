// GLSL -> SPIR-V with glslang (third_party, built by tools/build_deps.sh).
#include <glslang/Public/ShaderLang.h>
#include <SPIRV/GlslangToSpv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

extern "C" unsigned int *glsl_to_spirv(int stage, const char *src, size_t *words, char *log, size_t log_cap) {
    static bool ready = glslang::InitializeProcess();
    static TBuiltInResource res;
    if (!ready) return nullptr;
    if (!res.maxDrawBuffers) {
        memset(&res, 0, sizeof res);
        res.maxLights = 32; res.maxClipPlanes = 6; res.maxTextureUnits = 32; res.maxTextureCoords = 32;
        res.maxVertexAttribs = 32; res.maxVertexUniformComponents = 65536; res.maxVaryingFloats = 128;
        res.maxVertexTextureImageUnits = 32; res.maxCombinedTextureImageUnits = 80; res.maxTextureImageUnits = 32;
        res.maxFragmentUniformComponents = 65536; res.maxDrawBuffers = 8; res.maxVertexUniformVectors = 4096;
        res.maxVaryingVectors = 32; res.maxFragmentUniformVectors = 4096; res.maxVertexOutputVectors = 32;
        res.maxFragmentInputVectors = 32; res.minProgramTexelOffset = -8; res.maxProgramTexelOffset = 7;
        res.maxClipDistances = 8; res.maxCullDistances = 8; res.maxCombinedClipAndCullDistances = 8; res.maxSamples = 4;
        res.maxVertexOutputComponents = 128; res.maxFragmentInputComponents = 128; res.maxViewports = 16;
        res.limits.nonInductiveForLoops = res.limits.whileLoops = res.limits.doWhileLoops = true;
        res.limits.generalUniformIndexing = res.limits.generalAttributeMatrixVectorIndexing = res.limits.generalVaryingIndexing = true;
        res.limits.generalSamplerIndexing = res.limits.generalVariableIndexing = res.limits.generalConstantMatrixVectorIndexing = true;
    }
    EShLanguage l = stage ? EShLangFragment : EShLangVertex;
    EShMessages msg = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
    glslang::TShader sh(l);
    sh.setStrings(&src, 1);
    sh.setEnvInput(glslang::EShSourceGlsl, l, glslang::EShClientVulkan, 100);
    sh.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    sh.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    if (!sh.parse(&res, 450, false, msg)) { snprintf(log, log_cap, "%s", sh.getInfoLog()); return nullptr; }
    glslang::TProgram pr;
    pr.addShader(&sh);
    if (!pr.link(msg)) { snprintf(log, log_cap, "%s", pr.getInfoLog()); return nullptr; }
    std::vector<unsigned int> v;
    glslang::SpvOptions o;
    glslang::GlslangToSpv(*pr.getIntermediate(l), v, &o);
    unsigned int *r = (unsigned int *)malloc(v.size() * 4);
    memcpy(r, v.data(), v.size() * 4);
    *words = v.size();
    return r;
}
