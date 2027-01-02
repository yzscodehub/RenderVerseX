#include "Transport.h"

#include "Bvh.h"
#include "Environment.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>

namespace RVX::Reference
{
namespace
{
    constexpr float Pi = std::numbers::pi_v<float>;
    constexpr float Offset = 0.00002f; // metres, only for this room-scale fixture

    uint64 Mix(uint64 v)
    {
        v = (v ^ (v >> 30)) * 0xbf58476d1ce4e5b9ull;
        v = (v ^ (v >> 27)) * 0x94d049bb133111ebull;
        return v ^ (v >> 31);
    }

    float Max(Vec3 c) { return std::max({c.x,c.y,c.z}); }

    Vec4 SampleTexture(const Texture& image, Vec2 uv)
    {
        const Vec2 dims(float(image.width),float(image.height));
        const Vec2 p=glm::fract(uv)*dims-0.5f;
        const auto x=int32(std::floor(p.x)), y=int32(std::floor(p.y));
        const Vec2 w=glm::fract(p);
        const auto fetch=[&](int32 a,int32 b)
        {
            const uint32 i=uint32(a+int32(image.width))%image.width;
            const uint32 j=uint32(b+int32(image.height))%image.height;
            return image.linear[size_t(j)*image.width+i];
        };
        return glm::mix(glm::mix(fetch(x,y),fetch(x+1,y),w.x),
                        glm::mix(fetch(x,y+1),fetch(x+1,y+1),w.x),w.y);
    }

    Vec3 Local(Vec3 n, float cosTheta, float azimuth)
    {
        const Vec3 t=glm::normalize(glm::cross(std::abs(n.z)<0.95f ? Vec3(0,0,1) : Vec3(1,0,0),n));
        const float r=std::sqrt(std::max(0.f,1.f-cosTheta*cosTheta));
        return n*cosTheta+r*(t*std::cos(azimuth)+glm::cross(n,t)*std::sin(azimuth));
    }

    float Pow5(float x) { return x*x*x*x*x; }

    // Exact Fresnel reflectance of a parallel, lossless thin dielectric slab
    // in air. Both interfaces collapse to one event, without interior bending.
    float ThinReflectance(float cosine,float ior)
    {
        const float c=std::clamp(cosine,0.f,1.f);
        if (ior==1) return 0;
        const float t=std::sqrt(std::max(0.f,1.f-(1-c*c)/(ior*ior)));
        const float s=(c-ior*t)/(c+ior*t), p=(t-ior*c)/(t+ior*c);
        const float f=0.5f*(s*s+p*p);
        return 2*f/(1+f);
    }

    struct Layers
    {
        Vec3 albedo{}, f0{};
        float roughness=0, coat=0, specular=0;
        bool metal=false;

        explicit Layers(const Surface& s,const MaterialSourceData& m)
        {
            metal=m.metallicFactor==1.f;
            coat=m.clearcoatFactor;
            albedo=metal ? Vec3(0) : s.color;
            f0=metal ? s.color : Vec3(0.04f);
            roughness=metal ? m.roughnessFactor : m.clearcoatRoughness;
            specular=metal ? 1.f : (coat>0 ? 0.35f : 0.f);
        }

        bool Delta() const { return metal && roughness==0; }

        Vec3 Fresnel(float cosine) const
        {
            return (f0+(Vec3(1)-f0)*Pow5(1-std::clamp(cosine,0.f,1.f)))*(metal ? 1.f : coat);
        }
    };

    struct Evaluation
    {
        Vec3 diffuse{},specular{};
        float diffusePdf=0,specularPdf=0;
    };

    // The two continuous proposals are sampled as separate estimators.
    // Each PDF includes the probability of choosing that lobe.
    Evaluation Evaluate(const Layers& bsdf, Vec3 n, Vec3 wo, Vec3 wi)
    {
        Evaluation r;
        const float ni=glm::dot(n,wi), no=glm::dot(n,wo);
        if (ni<=0 || no<=0) return r;
        const float diffuse=ni/Pi;
        r.diffuse=bsdf.albedo*diffuse;
        r.diffusePdf=(1-bsdf.specular)*diffuse;
        if (bsdf.specular<=0) return r;
        if (!bsdf.metal)
        {
            // Single-scatter coat above Lambertian base, no internal reflections.
            r.diffuse *= (1-bsdf.Fresnel(no).x)*(1-bsdf.Fresnel(ni).x);
        }
        const Vec3 h=glm::normalize(wo+wi);
        const float nh=std::clamp(glm::dot(n,h),0.f,1.f);
        const float oh=glm::dot(wo,h);
        if (oh<=0 || nh<=0) return r;
        const float a=std::max(0.001f,bsdf.roughness*bsdf.roughness);
        const float q=(1-nh*nh)+nh*nh*a*a;
        const float d=a*a/(Pi*q*q);
        const auto g=[a](float x)
        {
            return 2*x/(x+std::sqrt(a*a+(1-a*a)*x*x));
        };
        r.specular=bsdf.Fresnel(oh)*(d*g(ni)*g(no)/(4*no));
        r.specularPdf=bsdf.specular*d*nh/(4*oh);
        return r;
    }

    float Power(float a,float b)
    {
        if (a<=0) return 0;
        if (b<=0) return 1;
        const double r=double(b)/a;
        return float(1/(1+r*r));
    }

    enum class Path : uint8 { Camera, Diffuse, Glossy, Glass };

    void Add(Radiance& result, Path first, Vec3 contribution, bool direct)
    {
        if (first==Path::Camera) result.background+=contribution;
        else if (first==Path::Glossy) result.glossy+=contribution;
        else if (first==Path::Glass) result.transmission+=contribution;
        else if (direct) result.direct+=contribution;
        else result.indirect+=contribution;
    }

    Ray Spawn(const Surface& s, Vec3 direction)
    {
        const float side=glm::dot(s.geometric,direction)<0 ? -1.f : 1.f;
        return {s.point+side*Offset*s.geometric,glm::normalize(direction)};
    }
}

Rng::Rng(uint32 seed,uint32 pixel,uint32 sample)
{
    state=Mix((uint64(pixel)<<32)|sample)^Mix(uint64(seed)+0x9e3779b97f4a7c15ull);
}

float Rng::Next()
{
    state+=0x9e3779b97f4a7c15ull;
    return float(Mix(state)>>40)*(1.f/16777216.f);
}

Ray Camera::Primary(float px,float py,uint32 width,uint32 height) const
{
    const float k=tanHalfY/float(height);
    const Vec3 direction=glm::normalize(forward+k*((2*px-float(width))*right+(float(height)-2*py)*up));
    const float z=glm::dot(forward,direction);
    return {eye,direction,nearZ/z,farZ/z};
}

bool FirstSurface(const Scene& scene,const Bvh& bvh,Ray ray,Surface& surface)
{
    for (uint32 attempt=0;attempt<128;++attempt)
    {
        Hit hit;
        if (!bvh.Intersect(ray,hit)) return false;
        const auto& tri=scene.triangles[hit.triangle];
        const auto& a=tri.v[0];
        const auto& b=tri.v[1];
        const auto& c=tri.v[2];
        const auto& m=scene.materials[tri.material];
        const float w=1-hit.u-hit.v;
        Vec4 color=m.params.baseColorFactor;
        if (m.baseTexture>=0)
            color*=SampleTexture(scene.textures[m.baseTexture],a.uv*w+b.uv*hit.u+c.uv*hit.v);
        if (m.params.alphaMode==MaterialSourceAlphaMode::Mask && color.a<m.params.alphaCutoff)
        {
            ray.tMin=std::nextafter(hit.t,ray.tMax+1.f);
            continue;
        }
        Vec3 face=glm::normalize(glm::cross(b.position-a.position,c.position-a.position));
        if (glm::dot(face,ray.direction)>0) face=-face;
        Vec3 normal=a.normal*w+b.normal*hit.u+c.normal*hit.v;
        normal=glm::dot(normal,normal)>1.e-12f ? glm::normalize(normal) : face;
        if (glm::dot(normal,face)<0) normal=-normal;
        if (glm::dot(normal,ray.direction)>=0) normal=face;
        surface={ray.origin+ray.direction*hit.t,normal,face,Vec3(color),tri.mesh,tri.material,hit.t};
        return true;
    }
    throw std::runtime_error("Too many consecutive masked surfaces");
}

Radiance Trace(const Scene& scene,const Bvh& bvh,const Environment& env,
               const Settings& settings,Ray ray,Rng& rng)
{
    Radiance result;
    Vec3 throughput(1);
    float previousPdf=0;
    Path first=Path::Camera;
    for (uint32 bounce=0;bounce<=settings.depth;++bounce)
    {
        Surface s;
        ++result.segments;
        if (!FirstSurface(scene,bvh,ray,s))
        {
            const float mis=previousPdf>0 ? Power(previousPdf,env.Pdf(ray.direction)) : 1.f;
            Add(result,first,throughput*env.Lookup(ray.direction)*mis,bounce==1);
            break;
        }
        const auto& m=scene.materials[s.material].params;
        Add(result,first,throughput*m.emissiveColor*m.emissiveStrength,bounce==1);
        if (bounce==settings.depth) break;
        const Vec3 wo=-ray.direction;
        const Vec3 n=s.normal;
        const float no=glm::dot(n,wo);
        const Layers bsdf(s,m);
        previousPdf=0;
        if (m.transmission==1.f)
        {
            if (rng.Next()<ThinReflectance(no,m.indexOfRefraction))
            {
                if (first==Path::Camera) first=Path::Glossy;
                const Vec3 wi=glm::reflect(-wo,n);
                if (glm::dot(wi,s.geometric)<=0) break;
                ray=Spawn(s,wi);
            }
            else
            {
                if (first==Path::Camera) first=Path::Glass;
                throughput*=s.color;
                ray=Spawn(s,-wo);
            }
        }
        else if (bsdf.Delta())
        {
            if (first==Path::Camera) first=Path::Glossy;
            const Vec3 wi=glm::reflect(-wo,n);
            if (glm::dot(wi,s.geometric)<=0) break;
            throughput*=bsdf.Fresnel(no);
            ray=Spawn(s,wi);
        }
        else
        {
            if (settings.candela>0)
            {
                const Vec3 vector=settings.pointPosition-s.point;
                const float radius=glm::length(vector);
                if (!(radius>2*Offset)) throw std::runtime_error("Point source on surface");
                const Vec3 wi=vector/radius;
                if (glm::dot(n,wi)>0 && glm::dot(s.geometric,wi)>0)
                {
                    Ray visibility=Spawn(s,wi);
                    const Vec3 segment=settings.pointPosition-visibility.origin;
                    visibility.direction=glm::normalize(segment);
                    visibility.tMax=glm::length(segment)-Offset;
                    Surface blocker;
                    ++result.segments;
                    if (!FirstSurface(scene,bvh,visibility,blocker))
                    {
                        const Evaluation e=Evaluate(bsdf,n,wo,wi);
                        const Vec3 scale=throughput*(settings.candela/(radius*radius));
                        Add(result,bounce==0 ? Path::Diffuse : first,scale*e.diffuse,bounce==0);
                        Add(result,bounce==0 ? Path::Glossy : first,scale*e.specular,bounce==0);
                    }
                }
            }
            if (settings.sampleEnvironment)
            {
                const float u0=rng.Next(), u1=rng.Next(), u2=rng.Next();
                const Vec3 wi=env.Sample(u0,u1,u2);
                if (glm::dot(n,wi)>0 && glm::dot(s.geometric,wi)>0)
                {
                    Surface blocker;
                    ++result.segments;
                    if (!FirstSurface(scene,bvh,Spawn(s,wi),blocker))
                    {
                        const float pdf=env.Pdf(wi);
                        if (!(pdf>0)) throw std::runtime_error("Invalid environment PDF");
                        const Evaluation e=Evaluate(bsdf,n,wo,wi);
                        const Vec3 scale=throughput*env.Lookup(wi)/pdf;
                        Add(result,bounce==0 ? Path::Diffuse : first,
                            scale*e.diffuse*Power(pdf,e.diffusePdf),bounce==0);
                        Add(result,bounce==0 ? Path::Glossy : first,
                            scale*e.specular*Power(pdf,e.specularPdf),bounce==0);
                    }
                }
            }
            const bool glossy=rng.Next()<bsdf.specular;
            const float u=rng.Next(), phi=2*Pi*rng.Next();
            Vec3 wi;
            if (glossy)
            {
                const float a=std::max(0.001f,bsdf.roughness*bsdf.roughness);
                const Vec3 h=Local(n,std::sqrt((1-u)/((1-u)+a*a*u)),phi);
                if (glm::dot(h,wo)<=0) break;
                wi=glm::reflect(-wo,h);
            }
            else wi=Local(n,std::sqrt(1-u),phi);
            if (glm::dot(wi,s.geometric)<=0) break;
            const Evaluation e=Evaluate(bsdf,n,wo,wi);
            const float pdf=glossy ? e.specularPdf : e.diffusePdf;
            if (!(pdf>0)) break;
            throughput*=(glossy ? e.specular : e.diffuse)/pdf;
            if (settings.sampleEnvironment) previousPdf=pdf;
            if (first==Path::Camera) first=glossy ? Path::Glossy : Path::Diffuse;
            ray=Spawn(s,wi);
        }
        if (Max(throughput)<=0) break;
        if (settings.roulette && bounce>=3)
        {
            const float survive=std::clamp(Max(throughput),0.05f,0.95f);
            if (rng.Next()>=survive) break;
            throughput/=survive;
        }
    }
    return result;
}

void TestTransport()
{
    const auto check=[](bool valid,const char* msg){ if (!valid) throw std::runtime_error(msg); };
    const Vec3 up(0,1,0);
    Scene scene;
    scene.materials.resize(1);
    auto& m=scene.materials[0].params;
    m.metallicFactor=0;
    m.specularFactor=0;
    Triangle triangle;
    triangle.v={Vertex{{-4,0,-4},up,{}},Vertex{{0,0,4},up,{}},Vertex{{4,0,-4},up,{}}};
    scene.triangles.push_back(triangle);
    const Bvh bvh(scene.triangles);
    const Ray primary{{0,1,0},-up};
    const Environment unit(Vec3(1));
    for (bool mis : {false,true})
    {
        for (float value : {0.f,0.18f,1.f})
        {
            m.baseColorFactor=Vec4(Vec3(value),1);
            glm::dvec3 sum(0);
            constexpr uint32 samples=65536;
            for (uint32 i=0;i<samples;++i)
            {
                Rng rng(2603,17,i);
                const auto light=Trace(scene,bvh,unit,{1,mis,false},primary,rng);
                check(Max(glm::abs(light.Total()-light.direct))==0,"One-bounce decomposition failed");
                sum+=glm::dvec3(light.Total());
            }
            check(glm::length(sum/double(samples)-glm::dvec3(value))<0.012,"Diffuse white furnace failed");
        }
    }
    m.metallicFactor=1;
    m.roughnessFactor=0;
    m.baseColorFactor=Vec4(0.6f,0.3f,0.1f,1);
    Rng rng(13,5,7);
    const auto mirror=Trace(scene,bvh,unit,{},primary,rng);
    check(Max(glm::abs(mirror.glossy-Vec3(m.baseColorFactor)))<1.e-5f,"Normal-incidence mirror mismatch");
    check(std::abs(ThinReflectance(1.f,1.5f)-2.f*.04f/1.04f)<1.e-6f,"Glass mismatch");
    Texture strip{2,1,{Vec4(0),Vec4(1)}};
    check(SampleTexture(strip,Vec2(0)).x==0.5f && SampleTexture(strip,Vec2(-.25f,0)).x==1,
          "Repeat or linear sampling failed");
    m.metallicFactor=0;
    m.alphaMode=MaterialSourceAlphaMode::Mask;
    m.baseColorFactor.a=m.alphaCutoff;
    Surface sample;
    check(FirstSurface(scene,bvh,primary,sample),"Alpha equality must survive");
    m.baseColorFactor.a=0;
    check(!FirstSurface(scene,bvh,primary,sample),"Masked hole failed");
    m.alphaMode=MaterialSourceAlphaMode::Opaque;
    m.baseColorFactor=Vec4(.18f,.18f,.18f,1);
    const Environment dark(Vec3(0));
    Settings point{1,true,false};
    point.candela=100;
    // Normal illuminance at 1, 2 and 4 metres. A diffuse grey card should
    // return rho*E/pi. Tilting the light 60 degrees should halve this value.
    for (float r:{1.f,2.f,4.f})
    {
        for (float cosine:{1.f,0.5f})
        {
            point.pointPosition=Vec3(std::sqrt(1-cosine*cosine),cosine,0)*r;
            const auto value=Trace(scene,bvh,dark,point,primary,rng);
            const float expected=.18f*100*cosine/(r*r*Pi);
            check(Max(glm::abs(value.direct-Vec3(expected)))<.00001f &&
                  value.Total()==value.direct,"Point photometry mismatch");
        }
    }
    Scene occluded=scene;
    for (auto& v:triangle.v) v.position.y+=1.5f;
    occluded.triangles.push_back(triangle);
    point.pointPosition=Vec3(0,2,0);
    check(Trace(occluded,Bvh(occluded.triangles),dark,point,primary,rng).Total()==Vec3(0),
          "Direct lighting crossed the blocker");
    m.transmission=1;
    m.baseColorFactor=Vec4(1);
    int reflected=0;
    for (uint32 i=0;i<8192;++i)
    {
        const auto v=Trace(scene,bvh,unit,{1,true,false},primary,rng);
        check(v.Total()==Vec3(1) && (v.glossy==Vec3(1) || v.transmission==Vec3(1)),
              "Glass lobe split failed");
        reflected+=v.glossy.x==1;
    }
    check(std::abs(float(reflected)/8192-ThinReflectance(1,1.5f))<.012f,"Thin Fresnel distribution");
    m.transmission=0;
    m.baseColorFactor=Vec4(.45f,.36f,.27f,1);
    for (bool metal:{false,true})
    {
        m.metallicFactor=metal ? 1.f : 0.f;
        m.clearcoatFactor=metal ? 0.f : 1.f;
        m.roughnessFactor=m.clearcoatRoughness=.38729833f;
        glm::dvec3 sums[2]{glm::dvec3(0),glm::dvec3(0)};
        for (int k=0;k<2;++k)
            for (uint32 i=0;i<65536;++i)
            {
                Rng random(19+k,33,i);
                const auto v=Trace(scene,bvh,unit,{1,k==1,false},primary,random);
                sums[k]+=glm::dvec3(v.Total())/65536.0;
            }
        check(glm::length(sums[0]-sums[1])<.012 && sums[1].x>.2 && sums[1].x<.6,
              "Glossy MIS and BSDF estimators disagree");
    }
}
}
