#pragma once
#include "geometry_detail.hpp"

namespace RenderScene::Detail
{
    // One whole-mesh BLAS per coarse level. Collapse to an existing endpoint,
    // keeping its original material attributes. Disjoint one-rings can be
    // updated together, then adjacency is rebuilt on the streaming worker.
    inline Page Reduce(const Topology& mesh,unsigned level)
    {
        if (level<3 || level>5 || mesh.faces.size()<32) return {};
        const auto& vertices=mesh.vertices;
        struct Triangle { std::array<unsigned,3> v; V n; };
        std::vector<Triangle> triangles;
        std::vector<bool> fixed(vertices.size());
        for (unsigned i=0;i<vertices.size();++i)
            if (mesh.weld[i]!=i) fixed[i]=fixed[mesh.weld[i]]=true;
        for (const auto& face:mesh.faces)
        {
            if (!(face.altitude>=1.e-5f)) return {};
            triangles.push_back({{face.index[0],face.index[1],face.index[2]},face.normal});
            for (unsigned k=0;k<3;++k)
            {
                const int other=face.neighbour[k];
                if (other<0 || Dot(face.normal,mesh.faces[other].normal)<0.90f)
                    fixed[face.index[k]]=fixed[face.index[(k+1)%3]]=true;
            }
        }
        const size_t goal=triangles.size()/(level==3?2u:level==4?4u:10u);
        std::vector<float> errors(vertices.size());
        std::vector<std::vector<unsigned>> rings(vertices.size());
        float peak=0;
        struct Move { unsigned from,to; float error,cost; };
        for (unsigned pass=0;pass<32 && triangles.size()>goal+1;++pass)
        {
            for (auto& ring:rings) ring.clear();
            for (unsigned t=0;t<triangles.size();++t)
                for (auto i:triangles[t].v) rings[i].push_back(t);
            std::vector<Move> moves;
            for (unsigned i=0;i<vertices.size();++i)
            {
                if (fixed[i] || rings[i].size()<3 || rings[i].size()>32) continue;
                // Require a single closed fan. Reject bow-tie vertices and
                // inconsistent winding even on malformed source meshes.
                std::array<unsigned,32> next{},prev{};
                unsigned count=0;
                for (auto t:rings[i])
                {
                    const auto& v=triangles[t].v;
                    unsigned k=v[0]==i?0u:v[1]==i?1u:2u;
                    next[count]=v[(k+1)%3];
                    prev[count++]=v[(k+2)%3];
                }
                unsigned cursor=next[0],steps=0;
                do
                {
                    unsigned j=0;
                    while (j<count && next[j]!=cursor) ++j;
                    if (j==count) break;
                    cursor=prev[j];
                    ++steps;
                } while (cursor!=next[0] && steps<count);
                if (cursor!=next[0] || steps!=count) continue;
                Move best{i,i,0,1.e30f};
                const auto& a=vertices[i];
                for (unsigned k=0;k<count;++k)
                {
                    unsigned j=next[k];
                    const auto& b=vertices[j];
                    if (rings[j].size()>32 || a.color!=b.color) continue;
                    if (Dot(a.n,a.n)>0.5f && Dot(a.n,b.n)<0.93f) continue;
                    // Link condition: only the two opposite vertices may be
                    // shared. Never fold a tetrahedron into a double face.
                    unsigned common=0;
                    for (auto t:rings[j])
                    {
                        const auto& v=triangles[t].v;
                        unsigned l=v[0]==j?0u:v[1]==j?1u:2u;
                        auto n=v[(l+1)%3];
                        if (std::find(next.begin(),next.begin()+count,n)!=next.begin()+count) ++common;
                    }
                    if (common!=2 || (count==3 && rings[j].size()==3)) continue;
                    float error=0;
                    bool valid=true;
                    for (unsigned l=0;l<count;++l)
                    {
                        const auto& u=vertices[next[l]];
                        const auto& v=vertices[prev[l]];
                        const V normal=triangles[rings[i][l]].n;
                        error=(std::max)(error,std::abs(Dot(normal,b.p-a.p)));
                        if (next[l]==j || prev[l]==j) continue;
                        const V newArea=Cross(u.p-b.p,v.p-b.p);
                        if (Dot(Unit(newArea),normal)<0.97f) { valid=false; break; }
                        if (mesh.textured)
                        {
                            // Bound texture drift at the removed corner using
                            // the new triangle's affine UV interpolation.
                            const float area=Dot(newArea,newArea);
                            if (area<1.e-18f) { valid=false; break; }
                            float x=Dot(Cross(a.p-b.p,v.p-b.p),newArea)/area;
                            float y=Dot(Cross(u.p-b.p,a.p-b.p),newArea)/area;
                            V delta=b.uv+(u.uv-b.uv)*x+(v.uv-b.uv)*y-a.uv;
                            if (Dot(delta,delta)>1.e-6f) { valid=false; break; }
                        }
                    }
                    if (!valid) continue;
                    error+=errors[i];
                    const float cost=error+0.001f*Length(a.p-b.p);
                    if (cost<best.cost) best={i,j,error,cost};
                }
                if (best.from!=best.to) moves.push_back(best);
            }
            std::sort(moves.begin(),moves.end(),[](auto a,auto b){
                return a.cost==b.cost?a.from<b.from:a.cost<b.cost;
            });
            std::vector<bool> busy(vertices.size());
            size_t removed=0;
            for (auto m:moves)
            {
                if (triangles.size()<=goal+removed+1) break;
                if (busy[m.from] || busy[m.to]) continue;
                bool overlap=false;
                for (auto t:rings[m.from]) for (auto v:triangles[t].v) if (busy[v]) overlap=true;
                if (overlap) continue;
                busy[m.from]=true;
                for (auto t:rings[m.from])
                {
                    auto& face=triangles[t];
                    for (auto& v:face.v)
                    {
                        if (v==m.from) v=m.to;
                        busy[v]=true;
                    }
                    V a=vertices[face.v[0]].p;
                    face.n=Unit(Cross(vertices[face.v[1]].p-a,vertices[face.v[2]].p-a));
                }
                errors[m.to]=(std::max)(errors[m.to],m.error);
                peak=(std::max)(peak,m.error);
                removed+=2;
            }
            if (!removed) break;
            std::erase_if(triangles,[](const auto& t){
                return t.v[0]==t.v[1] || t.v[1]==t.v[2] || t.v[2]==t.v[0];
            });
        }
        if (triangles.empty() || triangles.size()*10>mesh.faces.size()*9) return {};
        std::vector<uint32_t> remap(vertices.size(),UINT32_MAX),indices;
        std::vector<Vertex> points;
        for (auto& t:triangles) for (auto v:t.v)
        {
            if (remap[v]==UINT32_MAX)
            {
                remap[v]=uint32_t(points.size());
                auto vertex=vertices[v];
                if (Dot(vertex.n,vertex.n)<0.5f) vertex.n=Unit(mesh.weighted[mesh.weld[v]],t.n);
                points.push_back(vertex);
            }
            indices.push_back(remap[v]);
        }
        return mesh.Encode(points,indices,peak);
    }
}
