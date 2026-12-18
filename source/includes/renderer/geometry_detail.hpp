#pragma once
#include "writer.hpp"
#include <array>
#include <bit>
#include <cstdint>
#include <map>
#include <vector>

// Immutable object-space triangle pages. Separate topology from the adapter's
// drawables and from DXR resource lifetimes. All distances are in metres.
namespace RenderScene::Detail
{
    constexpr unsigned FacesPerPage = 48, MaxPages = 128, PageBytes = 128*1024;
    struct V
    {
        float x=0, y=0, z=0;
        V operator+(V b) const { return {x+b.x,y+b.y,z+b.z}; }
        V operator-(V b) const { return {x-b.x,y-b.y,z-b.z}; }
        V operator*(float f) const { return {x*f,y*f,z*f}; }
    };
    inline float Dot(V a,V b) { return a.x*b.x+a.y*b.y+a.z*b.z; }
    inline V Cross(V a,V b) { return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x}; }
    inline float Length(V v) { return std::sqrt(Dot(v,v)); }
    inline V Unit(V v,V fallback={})
    {
        const float l = Length(v);
        return l>1.e-9f ? v*(1.f/l) : fallback;
    }
    inline bool Finite(V v) { return std::isfinite(Dot(v,v)); }
    inline V Decode(uint32_t n)
    {
        const float x=float(n&65535u)*(2.f/65535.f)-1.f,y=float(n>>16)*(2.f/65535.f)-1.f;
        const float z=1.f-std::abs(x)-std::abs(y);
        if (z>=0) return Unit({x,y,z});
        return Unit({std::copysign(1.f-std::abs(y),x),std::copysign(1.f-std::abs(x),y),z});
    }
    inline float Half(uint32_t u)
    {
        int e=int((u>>10)&31);
        return std::ldexp(float((u&1023)+(e?1024:0))*((u&32768)?-1.f:1.f),(e?e:1)-25);
    }
    inline uint32_t PackHalf(float x)
    {
        const uint32_t sign=x<0.f ? 32768u : 0u;
        x=(std::min)(65504.f,std::abs(x));
        if (x<0x1p-14f) return sign | uint32_t(x*16777216.f+0.5f);
        return sign | ((std::bit_cast<uint32_t>(x)-0x38000000u+4096u)>>13);
    }
    struct Vertex { V p,n,uv; uint32_t color=0; };
    struct Page
    {
        Geometry mesh{};
        std::vector<uint32_t> words;
        float deviation=0; // Peak distance from a source triangle plane, in object space.
        bool Valid() const
        {
            constexpr auto attributes=GeometryFlags::HasNormals|GeometryFlags::HasUvs|GeometryFlags::Tangents|GeometryFlags::HasColors|GeometryFlags::UnitUV;
            if (!(deviation>=0.f && deviation<1.e6f) || mesh.Reserved || (mesh.Flags&~attributes) || !(mesh.Flags&GeometryFlags::HasNormals) ||
                !mesh.Vertices || !mesh.Indices || mesh.Indices%3 || words.size()>PageBytes/4 ||
                GeometryPayload(mesh)!=words.size()*4ull) return false;
            for (size_t j=0;j<size_t(mesh.Vertices)*3;++j)
                if (!(std::abs(std::bit_cast<float>(words[j]))<1.e6f)) return false;
            for (size_t j=0;j<mesh.Indices;++j)
                if (words[mesh.Vertices*3+j]>=mesh.Vertices) return false;
            return true;
        }
    };
    struct Region
    {
        V centre;
        float radius=0, error=0;
        bool bands=false;
    };
    enum class Auxiliary : uint32_t { Color, SecondUV, UV10Rgb4 };
    inline uint32_t InterpolateAux(Auxiliary layout,V w,uint32_t a,uint32_t b,uint32_t c)
    {
        if (layout==Auxiliary::SecondUV)
        {
            auto uv=[&](unsigned shift) {
                return PackHalf(Dot(w,{Half(a>>shift),Half(b>>shift),Half(c>>shift)}));
            };
            return uv(0)|(uv(16)<<16);
        }
        auto channel=[&](unsigned shift,uint32_t mask){
            float v=Dot(w,{float((a>>shift)&mask),float((b>>shift)&mask),float((c>>shift)&mask)});
            return uint32_t(std::clamp(v+0.5f,0.f,float(mask)))<<shift;
        };
        if (layout==Auxiliary::UV10Rgb4)
            return channel(0,1023)|channel(10,1023)|channel(20,15)|channel(24,15)|channel(28,15);
        return channel(0,255)|channel(8,255)|channel(16,255)|channel(24,255);
    }

    struct Source
    {
        Geometry mesh{};
        std::vector<uint32_t> words;
        uint32_t profile=0;
        float bevel=0.005f;
        Auxiliary auxiliary=Auxiliary::Color;
    };

    // The projected control points are shared by both orientations of a
    // welded edge. Preserve hard creases and unmatched page boundaries.
    inline V PNControl(V a,V b,V n) { return a+((b-a)-n*Dot(b-a,n))*(1.f/3.f); }
    struct Patch
    {
        Vertex v[3];
        V control[3][2]{},middle{};
        struct Band { V shift{},normal{}; float width=0; } band[3];
        float bend[3]{};
        bool Changes(unsigned level,bool relief) const
        {
            if (!level) return false;
            for (unsigned k=0;k<3;++k)
                if (band[k].width>0 || (level==2 && bend[k]>0)) return true;
            return level==2 && relief;
        }
        V Evaluate(V w) const
        {
            const float a=w.x,b=w.y,c=w.z;
            return v[0].p*(a*a*a)+v[1].p*(b*b*b)+v[2].p*(c*c*c)+middle*(6*a*b*c)+
                (control[0][0]*a+control[0][1]*b)*(3*a*b)+
                (control[1][0]*b+control[1][1]*c)*(3*b*c)+
                (control[2][0]*c+control[2][1]*a)*(3*c*a);
        }
    };
    struct Topology
    {
        struct Face
        {
            uint32_t index[3]{},group=UINT32_MAX;
            int neighbour[3]{-1,-1,-1};
            V normal{},area{};
            float altitude=0;
        };
        struct Group { Region region; std::vector<uint32_t> faces; };
        std::vector<Vertex> vertices;
        std::vector<Face> faces;
        std::vector<Group> groups;
        std::vector<uint32_t> weld;
        std::vector<V> weighted;
        bool textured=false,tangents=false,colored=false,unitUV=false;
        bool preserveSheet=false;
        float radius=0;
        Auxiliary auxiliary=Auxiliary::Color;

        bool Build(const Source& src)
        {
            vertices.clear();
            faces.clear();
            groups.clear();
            weld.clear();
            weighted.clear();
            const auto& g=src.mesh;
            if (!g.Vertices || g.Vertices>65536 || !g.Indices || g.Indices%3 ||
                g.Indices>3*MaxPages*FacesPerPage || g.Reserved ||
                (g.Flags&~(GeometryFlags::HasUvs|GeometryFlags::HasNormals|GeometryFlags::Tangents|GeometryFlags::HasColors|GeometryFlags::UnitUV)) ||
                src.words.size()*4ull!=GeometryPayload(g)) return false;
            const auto* pos=src.words.data();
            const auto* idx=pos+g.Vertices*3;
            const auto* uv=idx+g.Indices;
            textured=(g.Flags&GeometryFlags::HasUvs)!=0;
            unitUV=(g.Flags&GeometryFlags::UnitUV)!=0;
            if (unitUV && !textured) return false;
            tangents=textured && (g.Flags&GeometryFlags::Tangents);
            colored=(g.Flags&GeometryFlags::HasColors)!=0;
            const auto* colors=uv+(textured?g.Vertices:0);
            const auto* normals=colors+(colored?g.Vertices:0);
            auxiliary=src.auxiliary;
            radius=std::clamp(src.bevel,0.f,0.015f);
            vertices.resize(g.Vertices);
            weld.resize(g.Vertices);
            weighted.resize(g.Vertices);
            // Weld positions for adjacency only. Keep the two original UV charts.
            std::map<std::array<float,3>,uint32_t> unique;
            for (uint32_t i=0;i<g.Vertices;++i)
            {
                auto& v=vertices[i];
                v.p={std::bit_cast<float>(pos[3*i]),std::bit_cast<float>(pos[3*i+1]),std::bit_cast<float>(pos[3*i+2])};
                if (!(Dot(v.p,v.p)<1.e11f)) return false;
                weld[i]=unique.try_emplace({v.p.x,v.p.y,v.p.z},i).first->second;
                if (unitUV) v.uv={UnitUVChannel(uv[i]),UnitUVChannel(uv[i]>>16),0};
                else if (textured)
                {
                    if ((uv[i]&0x7c00u)==0x7c00u || (uv[i]&0x7c000000u)==0x7c000000u) return false;
                    v.uv={Half(uv[i]),Half(uv[i]>>16),0};
                }
                if (colored)
                {
                    v.color=colors[i];
                    if (auxiliary==Auxiliary::SecondUV &&
                        ((v.color&0x7c00u)==0x7c00u || (v.color&0x7c000000u)==0x7c000000u)) return false;
                }
                if (g.Flags&GeometryFlags::HasNormals) v.n=Decode(normals[i]);
            }
            faces.resize(g.Indices/3);
            struct Edge { unsigned f=0,k=0,count=0; };
            std::map<uint64_t,Edge> edges;
            for (uint32_t f=0;f<faces.size();++f)
            {
                auto& face=faces[f];
                for (unsigned k=0;k<3;++k)
                    if ((face.index[k]=idx[3*f+k])>=g.Vertices) return false;
                V a=vertices[face.index[0]].p,b=vertices[face.index[1]].p,c=vertices[face.index[2]].p;
                face.area=Cross(b-a,c-a);
                face.normal=Unit(face.area);
                const float longest=(std::max)({Length(b-a),Length(c-b),Length(a-c)});
                if (longest<1.e-6f || !Finite(face.area)) continue;
                face.altitude=Length(face.area)/longest;
                if (face.altitude<1.e-5f) continue;
                for (unsigned k=0;k<3;++k)
                {
                    uint32_t i=weld[face.index[k]],j=weld[face.index[(k+1)%3]];
                    weighted[i]=weighted[i]+face.area;
                    auto& edge=edges[(uint64_t((std::min)(i,j))<<32)|(std::max)(i,j)];
                    if (++edge.count==1) { edge.f=f; edge.k=k; continue; }
                    auto& other=faces[edge.f];
                    if (edge.count==2 && weld[other.index[edge.k]]==j)
                    {
                        face.neighbour[k]=int(edge.f);
                        other.neighbour[edge.k]=int(f);
                    }
                    else if (edge.count==3 && other.neighbour[edge.k]>=0)
                    {
                        auto& adjacent=faces[other.neighbour[edge.k]];
                        for (auto& n:adjacent.neighbour) if (n==int(edge.f)) n=-1;
                        other.neighbour[edge.k]=-1;
                    }
                }
            }
            // A shallow single-sided sheet can sit just millimetres above a
            // decal. Cubic interpolation of its folds may push even a flat
            // triangle behind the decal. Keep the original depth across all
            // page boundaries. Explicit height profiles still own their relief.
            V area{};
            for (const auto& face:faces) area=area+face.area;
            const V axis=Unit(area);
            preserveSheet=!src.profile && Dot(axis,axis)>0.5f;
            float lo=0.f,hi=0.f;
            for (const auto& face:faces)
            {
                if (!preserveSheet) break;
                if (face.altitude<1.e-5f) continue;
                if (Dot(axis,face.normal)<0.98480775f) { preserveSheet=false; break; } // 10 degrees
                for (auto i:face.index)
                {
                    float d=Dot(vertices[i].p-vertices[faces.front().index[0]].p,axis);
                    lo=(std::min)(lo,d);
                    hi=(std::max)(hi,d);
                }
                if (hi-lo>0.05f) preserveSheet=false;
            }
            // Grow connected patches first, then fill unused room with nearby
            // source triangles. Edges between two groups are always locked.
            for (uint32_t f=0;f<faces.size();++f)
            {
                if (faces[f].group!=UINT32_MAX) continue;
                if (groups.empty() || groups.back().faces.size()==FacesPerPage) groups.emplace_back();
                auto& ids=groups.back().faces;
                size_t start=ids.size();
                auto add=[&](uint32_t id){
                    if (ids.size()<FacesPerPage && faces[id].group==UINT32_MAX)
                    {
                        ids.push_back(id);
                        faces[id].group=uint32_t(groups.size()-1);
                    }
                };
                add(f);
                for (;start<ids.size();++start)
                    for (int n:faces[ids[start]].neighbour) if (n>=0) add(uint32_t(n));
            }
            for (auto& group:groups)
            {
                auto& box=group.region;
                for (auto f:group.faces) for (auto i:faces[f].index) box.centre=box.centre+vertices[i].p;
                box.centre=box.centre*(1.f/float(group.faces.size()*3));
                for (auto f:group.faces) for (auto i:faces[f].index)
                    box.radius=(std::max)(box.radius,Length(vertices[i].p-box.centre));
                for (auto f:group.faces)
                {
                    if (faces[f].altitude<0.001f) continue;
                    const Patch patch=MakePatch(faces[f]);
                    for (unsigned k=0;k<3;++k)
                    {
                        box.bands|=patch.band[k].width>0;
                        box.error=(std::max)({box.error,patch.band[k].width,patch.bend[k]});
                    }
                    if (textured && src.profile)
                        box.error=(std::max)(box.error,(std::min)(0.006f,faces[f].altitude*0.01f));
                }
                box.error=(std::min)(box.error,box.radius*0.04f);
            }
            return true;
        }

        Patch MakePatch(const Face& face) const
        {
            Patch p{};
            for (unsigned k=0;k<3;++k)
            {
                auto i=face.index[k];
                auto& v=p.v[k];
                v=vertices[i];
                if (Dot(v.n,face.normal)<0.25f)
                {
                    V n=Unit(weighted[weld[i]]);
                    v.n=Dot(n,face.normal)>0.88f ? n : face.normal;
                }
            }
            V sum{};
            for (unsigned k=0;k<3;++k)
            {
                const auto& a=p.v[k];
                const auto& b=p.v[(k+1)%3];
                auto& handles=p.control[k];
                handles[0]=a.p+(b.p-a.p)*(1.f/3.f);
                handles[1]=b.p+(a.p-b.p)*(1.f/3.f);
                const int neighbour=face.neighbour[k];
                if (!preserveSheet && neighbour>=0 && faces[neighbour].group==face.group)
                {
                    const auto& other=faces[neighbour];
                    float cosine=Dot(face.normal,other.normal);
                    const float limit=(std::min)(face.altitude,other.altitude);
                    if (cosine>0.72f && limit>=0.001f)
                    {
                        const V start=handles[0],end=handles[1];
                        // Canonical endpoint normals give the same cubic curve
                        // even across a texture seam with duplicated vertices.
                        for (unsigned j=0;j<2;++j)
                        {
                            unsigned id=face.index[(k+j)%3];
                            const V u=vertices[id].p,v=j?a.p:b.p;
                            const V n=Unit(weighted[weld[id]]);
                            if (Dot(n,face.normal)<0.85f || Dot(n,other.normal)<0.85f) continue;
                            V delta=PNControl(u,v,n)-handles[j];
                            const float bound=(std::min)(0.035f,limit*0.15f);
                            handles[j]=handles[j]+delta*((std::min)(1.f,bound/(Length(delta)+1.e-9f)));
                        }
                        // On curved fans without an authored normal field,
                        // use a constrained Loop edge stencil. Anchor the
                        // original corners and keep only the normal component.
                        if (cosine<0.9995f && Length(vertices[face.index[k]].n)==0.f &&
                            Length(vertices[face.index[(k+1)%3]].n)==0.f)
                        {
                            V opposite{};
                            for (auto v:other.index)
                                if (weld[v]!=weld[face.index[k]] && weld[v]!=weld[face.index[(k+1)%3]])
                                    opposite=vertices[v].p;
                            V n=Unit(face.normal+other.normal);
                            V mid=(a.p+b.p)*0.5f;
                            V loop=mid*0.75f+(p.v[(k+2)%3].p+opposite)*0.125f;
                            float extent=(std::min)(0.035f,limit*0.1f);
                            V delta=n*(std::clamp(Dot(loop-mid,n),-extent,extent)*(4.f/3.f));
                            handles[0]=a.p+(b.p-a.p)*(1.f/3.f)+delta;
                            handles[1]=b.p+(a.p-b.p)*(1.f/3.f)+delta;
                        }
                        // Suppress sub-0.1 mm changes and keep both orientations straight.
                        float bend=(std::max)(Length(handles[0]-start),Length(handles[1]-end));
                        if (bend>=0.0001f) p.bend[k]=bend;
                        else { handles[0]=start; handles[1]=end; }
                    }
                    else if (cosine>-0.48f && limit>0.004f &&
                        Dot(p.v[(k+2)%3].p-a.p,other.normal)<-1.e-5f)
                    {
                        auto& band=p.band[k];
                        band.width=(std::min)(radius,limit*0.075f);
                        band.normal=Unit(face.normal+other.normal);
                        band.shift=band.normal*(-band.width*0.42f);
                    }
                }
                sum=sum+handles[0]+handles[1];
            }
            V centre=(p.v[0].p+p.v[1].p+p.v[2].p)*(1.f/3.f);
            V avg=sum*(1.f/6.f);
            p.middle=avg+(avg-centre)*0.5f;
            return p;
        }

        // Level zero preserves the original surface. Level one adds narrow
        // coplanar normal bands. Level two rounds the silhouette
        // and samples signed relief only in the interior of a patch.
        template<class Height>
        Page Bake(unsigned group,unsigned level,Height height,bool relief=true) const
        {
            if (group>=groups.size() || level>2) return {};
            std::vector<Vertex> points;
            std::vector<uint32_t> indices;
            bool valid=true;
            relief=relief && !preserveSheet && textured && level==2;
            float peak=0;
            for (auto f:groups[group].faces)
            {
                const auto& face=faces[f];
                const auto p=MakePatch(face);
                const size_t first=points.size();
                auto add=[&](Vertex v) {
                    if (level==2 && points.size()>=first+3)
                        peak=(std::max)(peak,std::abs(Dot(v.p-p.v[0].p,face.normal)));
                    points.push_back(v);
                    return uint32_t(points.size()-1);
                };
                auto tri=[&](unsigned a,unsigned b,unsigned c) {
                    const V e=points[b].p-points[a].p,h=points[c].p-points[a].p;
                    if (face.altitude>1.e-5f && Dot(Cross(e,h),face.normal)<=0) valid=false;
                    indices.insert(indices.end(),{a,b,c});
                };
                uint32_t corners[3];
                for (unsigned i=0;i<3;++i) corners[i]=add(p.v[i]);
                if (face.altitude<0.001f || !p.Changes(level,relief))
                {
                    tri(corners[0],corners[1],corners[2]);
                    continue;
                }
                const V centre={1.f/3.f,1.f/3.f,1.f/3.f};
                auto at=[&](V w) {
                    V pos=level==2 ? p.Evaluate(w) : p.v[0].p*w.x+p.v[1].p*w.y+p.v[2].p*w.z;
                    Vertex v{pos,Unit(p.v[0].n*w.x+p.v[1].n*w.y+p.v[2].n*w.z,face.normal),
                        p.v[0].uv*w.x+p.v[1].uv*w.y+p.v[2].uv*w.z};
                    if (colored)
                        v.color=InterpolateAux(auxiliary,w,p.v[0].color,p.v[1].color,p.v[2].color);
                    if (relief && (std::min)({w.x,w.y,w.z})>0.05f)
                    {
                        float limit=(std::min)(0.006f,face.altitude*0.01f);
                        v.p=v.p+face.normal*std::clamp(height(v.uv),-limit,limit);
                    }
                    return v;
                };
                const unsigned mid=add(at(centre));
                constexpr V axis[3]={{1,0,0},{0,1,0},{0,0,1}};
                for (unsigned k=0;k<3;++k)
                {
                    const unsigned j=(k+1)%3;
                    const auto& band=p.band[k];
                    const bool rounded=band.width>0;
                    unsigned last=corners[k],innerLast=last;
                    // Independent page boundaries remain single original edges.
                    const unsigned segments=rounded ? 2u*level :
                        (level==2 && p.bend[k]>0 ? (p.bend[k]>0.005f?4u:2u) : 1u);
                    for (unsigned step=1;step<=segments;++step)
                    {
                        const bool end=step==segments;
                        const float t=float(step)/float(segments);
                        const V w=axis[k]*(1-t)+axis[j]*t;
                        unsigned next=corners[j],inner=next;
                        if (!end)
                        {
                            auto edge=at(w);
                            if (rounded)
                            {
                                edge.n=band.normal;
                                if (level==2) edge.p=edge.p+band.shift;
                            }
                            next=inner=add(edge);
                            if (rounded)
                            {
                                const float inset=band.width*3.f/face.altitude;
                                inner=add(at(w*(1-inset)+centre*inset));
                            }
                        }
                        if (inner!=next) tri(last,next,inner);
                        if (last!=innerLast) tri(last,inner,innerLast);
                        if (relief && !rounded && face.altitude>0.04f)
                        {
                            const float s=(float(step)-0.5f)/float(segments);
                            const unsigned core=add(at((axis[k]*(1-s)+axis[j]*s)*0.6f+centre*0.4f));
                            tri(innerLast,inner,core);
                            tri(inner,mid,core);
                            tri(mid,innerLast,core);
                        }
                        else tri(innerLast,inner,mid);
                        last=next;
                        innerLast=inner;
                    }
                }
            }
            if (!valid) return {};
            return Encode(points,indices,peak);
        }

        Page Encode(const std::vector<Vertex>& points,const std::vector<uint32_t>& indices,float peak) const
        {
            Page out;
            out.deviation=peak;
            out.mesh={0,uint32_t(points.size()),uint32_t(indices.size()),GeometryFlags::HasNormals |
                (unitUV?GeometryFlags::UnitUV:0u) | (colored?GeometryFlags::HasColors:0u) | (textured?GeometryFlags::HasUvs:0u) | (tangents?GeometryFlags::Tangents:0u),0};
            auto& dst=out.words;
            dst.reserve(size_t(GeometryPayload(out.mesh)/4));
            for (auto v:points)
                for (float x:{v.p.x,v.p.y,v.p.z}) dst.push_back(std::bit_cast<uint32_t>(x));
            dst.insert(dst.end(),indices.begin(),indices.end());
            if (unitUV) for (auto v:points) dst.push_back(PackUnitUV(v.uv.x,v.uv.y));
            else if (textured) for (auto v:points) dst.push_back(PackHalf(v.uv.x)|(PackHalf(v.uv.y)<<16));
            if (colored) for (auto v:points) dst.push_back(v.color);
            for (auto v:points) dst.push_back(PackOctNormal(v.n.x,v.n.y,v.n.z));
            return out.Valid()?std::move(out):Page{};
        }
    };
}
