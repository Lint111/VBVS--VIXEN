#pragma once
#include "RecipeSchedule.h"
#include "Specialize.h"
#include "EditSpirv.h"
#include "Nodes/ShaderLibraryNode.h"
#include <fstream>
#include <vulkan/vulkan.h>
#include <chrono>
#include <filesystem>
#include <numeric>

namespace Vixen::RenderGraph::RecipeJit {
using Clock=std::chrono::steady_clock;
struct Module {
    VkDevice device;
    VkPipeline pipeline{};
    VkPipelineLayout layout{};
    double ns=0;
    inline static std::atomic<unsigned> allocated=0;
    explicit Module(VkDevice d):device(d) { ++allocated; }
    ~Module() { if (pipeline) vkDestroyPipeline(device,pipeline,nullptr); --allocated; }
};

// One cache per device. Vulkan synchronizes concurrent pipeline creation on
// an ordinary cache. Load once on a worker and save after joining the pool.
class Compiler {
    VkDevice device;
    VkPipelineLayout layout;
    std::filesystem::path path;
    std::once_flag init;
    VkPipelineCache cache{};
    std::shared_ptr<::ShaderManagement::ShaderDataBundle> source;
    std::atomic<unsigned> builds=0;
    Vixen::LockCensus::AtomicGate editing;
    std::unique_ptr<EditSpirv> editor;
    static constexpr size_t MaxBytes=32*1024*1024;
    void open() {
        VkPipelineCacheCreateInfo create{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        std::vector<char> bytes;
        std::ifstream in(path,std::ios::binary|std::ios::ate);
        auto n=std::streamoff(in.tellg());
        if (n>=std::streamoff(sizeof(VkPipelineCacheHeaderVersionOne)) && n<=MaxBytes) {
            bytes.resize(size_t(n));
            in.seekg(0);
            if (in.read(bytes.data(),n)) {
                create.pInitialData=bytes.data();
                create.initialDataSize=bytes.size();
            }
        }
        if (vkCreatePipelineCache(device,&create,nullptr,&cache)!=VK_SUCCESS) cache=VK_NULL_HANDLE;
        std::printf("[JIT_CACHE] bytes=%zu\n",create.initialDataSize);
    }
public:
    Compiler(VkDevice d,VkPhysicalDevice gpu,VkPipelineLayout l,decltype(source) input):device(d),layout(l),source(std::move(input)) {
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(gpu,&p);
        std::string filename="recipes-"+std::to_string(p.vendorID)+"-"+std::to_string(p.deviceID)+"-"+std::to_string(p.driverVersion);
        for (auto b:p.pipelineCacheUUID) filename+="-"+std::to_string(b);
        if (const auto* dir=std::getenv("VIXEN_CACHE_DIR")) path=dir;
        path/=filename+".bin";
    }
    ~Compiler() {
        if (!cache) return;
        try {
            size_t n=0;
            if (vkGetPipelineCacheData(device,cache,&n,nullptr)==VK_SUCCESS && n && n<=MaxBytes) {
                std::vector<char> bytes(n);
                if (vkGetPipelineCacheData(device,cache,&n,bytes.data())==VK_SUCCESS) {
                    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
                    auto tmp=path;
                    tmp+=".tmp";
                    std::ofstream file(tmp,std::ios::binary|std::ios::trunc);
                    file.write(bytes.data(),n);
                    file.close();
                    if (file) std::filesystem::rename(tmp,path);
                }
            }
        } catch (...) { std::fprintf(stderr,"recipe cache write failed\n"); }
        vkDestroyPipelineCache(device,cache,nullptr);
    }
    void retarget(VkPipelineLayout l,decltype(source) next) {
        editor.reset();
        layout=l;
        source=std::move(next);
    }
    auto compile(const Key& key) {
        try {
            std::call_once(init,[&]{open();});
            auto begin=Clock::now();
            const auto& v=*key.begin();
            auto code=specialize(source->GetSpirv(::ShaderManagement::ShaderStage::Compute),
                                 {v.at(0),v.at(1),v.at(2)});
            if (key.size()>1) {
                Key requests;
                for(auto it=std::next(key.begin());it!=key.end();++it) {
                    if (it->empty() || it->front()!=UINT32_MAX) throw std::logic_error("invalid unit key");
                    requests.emplace(it->begin()+1,it->end());
                }
                Vixen::LockCensus::AtomicGateGuard lock(editing);
                if(!editor) editor=std::make_unique<EditSpirv>(code);
                code=editor->apply(code,requests);
                std::printf("[SPLICE] units=%zu reuse=%zu words=%zu\n",requests.size(),editor->reused(),code.size());
            }
            auto entry=source->GetEntryPoint(::ShaderManagement::ShaderStage::Compute);
            auto result=std::make_shared<Module>(device);
            result->layout=layout;
            VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,nullptr,0,code.size()*4,code.data()};
            VkShaderModule shader;
            if (vkCreateShaderModule(device,&mi,nullptr,&shader)!=VK_SUCCESS)
                throw std::runtime_error("recipe module creation");
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.flags=VK_PIPELINE_CREATE_DISPATCH_BASE_BIT;
            ci.layout=layout;
            ci.stage={VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,nullptr,0,VK_SHADER_STAGE_COMPUTE_BIT,shader,entry.c_str()};
            auto status=vkCreateComputePipelines(device,cache,1,&ci,nullptr,&result->pipeline);
            vkDestroyShaderModule(device,shader,nullptr);
            if (status!=VK_SUCCESS) throw std::runtime_error("recipe pipeline creation");
            result->ns=std::chrono::duration<double,std::nano>(Clock::now()-begin).count();
            std::printf("[JIT_BUILD] modules=%u families=%zu us=%.2f\n",++builds,key.size(),result->ns/1000.);
            return result;
        } catch (const std::exception& error) {
            std::fprintf(stderr,"[JIT_FAILURE] %s\n",error.what());
            throw;
        }
    }
};

}
