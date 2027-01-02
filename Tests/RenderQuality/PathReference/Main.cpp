#include "Bvh.h"
#include "Environment.h"
#include "Scene.h"
#include "Transport.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <exception>
#include <fstream>
#include <iostream>
#include <mutex>
#include <numbers>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace RVX::Reference
{
namespace
{
    struct Pixel
    {
        // Little-endian, unexposed, row-major top to bottom, no temporal reuse.
        std::array<float, 15> channels{};
        float luminanceVariance = 0;
        float centerDistance = 0;
        uint32 centerMesh = ~0u;
        uint32 centerMaterial = ~0u;
        uint32 segments = 0;
    };
    static_assert(sizeof(Pixel)==80 && std::endian::native==std::endian::little);

    template<typename T>
    T Number(std::string_view s,T low,T high)
    {
        T value{};
        const auto [end,error]=std::from_chars(s.data(),s.data()+s.size(),value);
        if (end!=s.data()+s.size() || error!=std::errc{} || !(value>=low && value<=high))
            throw std::runtime_error("Invalid numeric argument");
        return value;
    }

    void Validate(const Scene& scene)
    {
        for (const auto& item:scene.materials)
        {
            const auto& m=item.params;
            if (m.workflow!=MaterialSourceWorkflow::MetallicRoughness ||
                (m.metallicFactor!=1.f && m.metallicFactor!=0.f) ||
                (m.metallicFactor>0 && m.clearcoatFactor>0) ||
                (m.metallicFactor==0 && m.transmission==0 && m.specularFactor!=0) ||
                (m.transmission!=0 && (m.transmission!=1 || m.roughnessFactor!=0 ||
                    m.thickness!=0 || m.metallicFactor!=0 || m.clearcoatFactor!=0 ||
                    m.indexOfRefraction<1 || m.specularFactor!=1)) ||
                (m.alphaMode==MaterialSourceAlphaMode::Blend && m.transmission!=1))
                throw std::runtime_error("Unsupported material at "+std::to_string(&item-scene.materials.data()));
        }
    }

    Pixel Estimate(const Camera& camera, uint32 x, uint32 y, uint32 count, uint32 seed,
                   const Scene& scene, const Bvh& bvh, const Environment& env, const Settings& settings)
    {
        constexpr uint32 width=2560, height=1440;
        Pixel out;
        Surface s;
        if (FirstSurface(scene,bvh,camera.Primary(x+.5f,y+.5f,width,height),s))
        {
            out.centerDistance=s.distance;
            out.centerMesh=s.mesh;
            out.centerMaterial=s.material;
        }
        std::array<glm::dvec3,5> sums{};
        for (auto& sum:sums) sum=glm::dvec3(0);
        double mean=0,m2=0;
        for (uint32 i=0;i<count;++i)
        {
            Rng random(seed,y*width+x,i);
            const float sx=random.Next(), sy=random.Next();
            const auto light=Trace(scene,bvh,env,settings,camera.Primary(x+sx,y+sy,width,height),random);
            const Vec3 total=light.Total();
            if (!std::isfinite(total.x+total.y+total.z) || glm::any(glm::lessThan(total,Vec3(0))))
                throw std::runtime_error("Invalid path contribution");
            sums[0]+=glm::dvec3(light.background);
            sums[1]+=glm::dvec3(light.direct);
            sums[2]+=glm::dvec3(light.indirect);
            sums[3]+=glm::dvec3(light.glossy);
            sums[4]+=glm::dvec3(light.transmission);
            out.segments+=light.segments;
            const double ySample=glm::dot(glm::dvec3(total),glm::dvec3(.2126,.7152,.0722));
            const double delta=ySample-mean;
            mean+=delta/double(i+1);
            m2+=delta*(ySample-mean);
        }
        for (size_t i=0;i<5;++i)
            for (int j=0;j<3;++j)
                out.channels[i*3+j]=float(sums[i][j]/double(count));
        out.luminanceVariance=float(m2/double(count-1));
        return out;
    }

    int Run(int argc,char** argv)
    {
        if (argc==2 && std::string_view(argv[1])=="--self-test")
        {
            TestRoom();
            TestBvh();
            TestEnvironment();
            TestTransport();
            std::cout<<"Passed: material, BVH, environment, transport\n";
            return 0;
        }
        if (argc!=21 || std::string_view(argv[1])!="--room")
            throw std::runtime_error("Use run.py for manifest-bound CPU captures");
        const auto start=std::chrono::steady_clock::now();
        const auto left=Number<uint32>(argv[4],0,2559), top=Number<uint32>(argv[5],0,1439);
        const auto width=Number<uint32>(argv[6],1,2560), height=Number<uint32>(argv[7],1,1440);
        const auto count=Number<uint32>(argv[8],2,65536), seed=Number<uint32>(argv[9],0,0xffffffffu);
        const auto workers=Number<uint32>(argv[10],1,64);
        const auto depth=Number<uint32>(argv[11],1,64);
        std::array<float,9> values;
        for (int i=0;i<9;++i) values[i]=Number<float>(argv[12+i],-1.e5f,1.e5f);
        const auto output=std::filesystem::path(argv[3]);
        if (left+width>2560 || top+height>1440 || std::filesystem::exists(output) ||
            !(values[6]>0 && values[6]<179 && values[7]>0 && values[8]>values[7]))
            throw std::runtime_error("Invalid film, existing path or lens");
        Camera cam;
        cam.eye={values[0],values[1],values[2]};
        cam.forward=glm::normalize(Vec3(values[3],values[4],values[5])-cam.eye);
        cam.right=glm::normalize(glm::cross(cam.forward,Vec3(0,1,0)));
        cam.up=glm::cross(cam.right,cam.forward);
        if (!std::isfinite(glm::length(cam.up))) throw std::runtime_error("Invalid camera orientation");
        cam.tanHalfY=std::tan(values[6]*std::numbers::pi_v<float>/360.f);
        cam.nearZ=values[7];
        cam.farZ=values[8];
        const auto package=std::filesystem::path(argv[2]);
        const Scene scene=LoadRoom(package);
        Validate(scene);
        const Environment env(package);
        const Bvh bvh(scene.triangles);
        const Settings settings{depth,true,true};
        std::vector<Pixel> film(size_t(width)*height);
        std::cout<<"Loaded "<<scene.triangles.size()<<" triangles and "<<scene.materials.size()
                 <<" materials. Rendering "<<width<<"x"<<height<<" at "<<count<<" spp\n"<<std::flush;
        std::exception_ptr fault;
        std::mutex lock;
        std::atomic<uint32> cursor{0};
        std::atomic<uint32> finished{0};
        {
            std::vector<std::jthread> pool;
            for (uint32 i=0;i<workers;++i)
                pool.emplace_back([&]()
                {
                    try
                    {
                        for (;;)
                        {
                            const uint32 y=cursor.fetch_add(1);
                            if (y>=height) break;
                            for (uint32 x=0;x<width;++x)
                                film[size_t(y)*width+x]=Estimate(cam,x+left,y+top,count,seed,scene,bvh,env,settings);
                            const auto n=++finished;
                            if (n%120==0 || n==height)
                                std::cout<<n<<"/"<<height<<" rows\n"<<std::flush;
                        }
                    }
                    catch (...)
                    {
                        std::lock_guard guard(lock);
                        if (!fault) fault=std::current_exception();
                        cursor.store(height);
                    }
                });
        }
        if (fault) std::rethrow_exception(fault);
        std::ofstream file;
        file.exceptions(std::ios::failbit|std::ios::badbit);
        file.open(output,std::ios::binary);
        file.write(reinterpret_cast<const char*>(film.data()),std::streamsize(film.size()*sizeof(Pixel)));
        file.close();
        std::cout<<"Elapsed "<<std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count()<<" s\n";
        return 0;
    }
}
}

int main(int argc,char** argv)
{
    try { return RVX::Reference::Run(argc,argv); }
    catch (const std::exception& error)
    {
        std::cerr<<error.what()<<'\n';
        return 1;
    }
}
