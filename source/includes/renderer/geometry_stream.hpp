#pragma once
#include "geometry_reduce.hpp"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace RenderScene::Detail
{
    // Feedback collisions only affect priority. The disk and BLAS caches always
    // verify the complete key. These four bins match ReportGeometry in HLSL.
    struct Feedback
    {
        static constexpr unsigned Words=512;
        uint32_t bits[4][Words]{};
        // Raster pass bins use placement keys shared by all pages of a
        // cover. A visible bit wins over any occluded/off-screen siblings.
        uint32_t raster[3][Words]{};
        unsigned Hidden(unsigned bit) const
        {
            unsigned word=bit/32, flag=1u<<(bit%32);
            if (raster[0][word]&flag) return 0;
            if (raster[1][word]&flag) return 1;
            return (raster[2][word]&flag)?2u:0u;
        }
        unsigned Priority(uint32_t offset,bool ignoreCamera=false) const
        {
            uint32_t bit=(offset*2654435761u)>>18;
            for (unsigned lane=ignoreCamera?1u:0u;lane<4;++lane)
                if (bits[lane][bit/32]&(1u<<(bit%32))) return 4-lane;
            return 0;
        }
    };
    static_assert(sizeof(Feedback)==14336);

    inline uint64_t Placement(const Instance& item)
    {
        uint64_t hash=item.Id^uint64_t(item.Owner);
        for (auto& row:item.Transform)
            for (float v:row) hash=(hash^std::bit_cast<uint32_t>(v))*1099511628211ull;
        return hash^(hash>>32);
    }

    struct DetailControl
    {
        float scale=1, fixed=0, gpuRatio=0, buildMs=0;
        unsigned hot=0,cool=0;
        void Observe(float occupancy,bool backlog)
        {
            if (fixed>0) { scale=fixed; return; }
            // Require repeated pressure. One upload spike or a slow lighting
            // pass alone must not lower geometry quality.
            bool busy=backlog || buildMs>2.5f || (gpuRatio>1.15f && buildMs>1.f);
            hot=(occupancy>0.85f || (busy && occupancy>0.5f))?hot+1:0;
            cool=occupancy<0.7f && !busy?cool+1:0;
            if (hot>=6) { scale=(std::min)(4.f,scale*1.08f); hot=0; }
            if (cool>=20) { scale=(std::max)(1.f,scale*0.96f); cool=0; }
        }
        // Coarse targets are whole meshes. Specular feedback protects
        // reflected objects even when the primary view cannot see them.
        unsigned Coarse(float diameter,unsigned hidden,unsigned priority) const
        {
            float pixels=diameter/scale;
            if (priority==3 || (priority==4 && pixels>16.f)) return 0;
            if (!hidden && pixels>32.f) return 0;
            if (priority==4) return 3u;
            if (priority==2) return pixels<24.f?4u:3u;
            if (priority==1) return pixels<12.f?5u:4u;
            return pixels<16.f?5u:pixels<64.f?4u:3u;
        }
    };
    inline V World(const Instance& inst,V p)
    {
        auto row=[&](const float* m){ return m[0]*p.x+m[1]*p.y+m[2]*p.z+m[3]; };
        return {row(inst.Transform[0]),row(inst.Transform[1]),row(inst.Transform[2])};
    }
    inline float Scale(const Instance& inst)
    {
        float s=0;
        for (auto& m:inst.Transform) s=(std::max)(s,Dot({m[0],m[1],m[2]},{m[0],m[1],m[2]}));
        return std::sqrt(s);
    }
    inline uint64_t PageBudget(uint64_t world,uint64_t base)
    {
        const uint64_t ceiling=world*7/10;
        return base>=ceiling ? 0 : (std::min)({world/10,uint64_t(64)<<20,ceiling-base});
    }

    // A cover is all or nothing. Repeated placements need additional
    // instance slots, but their shared BLAS are charged only once.
    struct CoverBudget
    {
        uint64_t remaining;
        size_t room;
        bool Reserve(uint64_t bytes,size_t instances)
        {
            if (bytes>remaining || instances>room) return false;
            remaining-=bytes;
            room-=instances;
            return true;
        }
    };

    struct View
    {
        V eye{},ahead{},velocity{};
        float focal=540.f;
        bool valid=false;
        void Update(V camera,float seconds,float focalPixels,bool cut)
        {
            V delta=camera-eye;
            if (!valid || cut || seconds<=0 || seconds>0.5f || Length(delta)>25.f) velocity={};
            else
            {
                V sample=delta*(1.f/seconds);
                velocity=velocity*0.7f+sample*0.3f;
            }
            eye=camera;
            ahead=eye+velocity*((std::min)(1.5f,60.f/(0.01f+Length(velocity))));
            focal=std::clamp(focalPixels,128.f,8192.f);
            valid=Finite(eye) && Finite(ahead) && std::isfinite(focal);
        }
        float Distance(V p,float r) const
        {
            const V line=ahead-eye;
            V d=p-eye;
            float t=std::clamp(Dot(d,line)/(0.01f+Dot(line,line)),0.f,1.f);
            return (std::max)(0.f,Length(d-line*t)-r)+t*5.f;
        }
        unsigned Level(const Instance& instance,Region bounds,unsigned feedback,unsigned prior,
                       bool hybridStatic=false,float peak=-1.f,unsigned* reduced=nullptr,float errorScale=1.f) const
        {
            float s=Scale(instance);
            float d=Distance(World(instance,bounds.centre),bounds.radius*s);
            if (!valid || !(d<36.f) || !(s>0)) return 0;
            const float pixels=focal*bounds.error*s/((0.25f+d)*errorScale);
            float importance=feedback>=3 ? 1.f : (feedback?0.65f:0.5f);
            float displacement=pixels;
            if (hybridStatic && feedback<3 && d>4.f)
            {
                // A baked page measures the actual out-of-plane motion. Keep
                // the original band test below for changes to shading normals.
                if (peak>=0.f) displacement=(std::min)(pixels,focal*peak*s/(0.25f+d));
                importance*=feedback==2 ? 0.75f : 0.5f;
            }
            const float high=prior==2?0.32f:0.52f, low=prior?0.09f:0.15f;
            if (displacement*importance>high) return 2;
            const unsigned level=pixels*importance>low ? 1u : 0u;
            if (reduced && hybridStatic && d>4.f)
            {
                const float original=pixels*(feedback>=3 ? 1.f : (feedback?0.65f:0.5f));
                if (original>high || (!level && original>low)) ++*reduced;
            }
            return level;
        }
    };

    inline uint64_t Mix(uint64_t x)
    {
        x=(x^(x>>30))*0xbf58476d1ce4e5b9ull;
        x=(x^(x>>27))*0x94d049bb133111ebull;
        return x^(x>>31);
    }
    inline uint64_t HashWords(uint64_t seed,const std::vector<uint32_t>& data)
    {
        for (uint32_t x:data) seed=(seed^x)*1099511628211ull;
        return Mix(seed);
    }
    inline uint64_t ContentKey(const Source& src)
    {
        // Exclude the transient mesh ID and any texture addresses.
        uint64_t layout=(uint64_t(src.mesh.Vertices)<<32)|src.mesh.Indices;
        uint64_t style=(uint64_t(src.mesh.Flags)<<32)|std::bit_cast<uint32_t>(src.bevel);
        return HashWords(Mix(layout)^Mix(style)^Mix(src.profile+0x40000u+(uint32_t(src.auxiliary)<<8)),src.words);
    }
    inline uint64_t PageKey(uint64_t asset,unsigned part,unsigned level)
    {
        // Keep keys for existing fine pages. Coarse BLAS cover the
        // entire mesh and occupy a disjoint domain.
        return Mix(asset^Mix(level>=3 ? 0x7265647563650000ull+level : uint64_t(part)*4+level));
    }
    inline uint64_t Cell(V p)
    {
        auto coord=[](float x){ return uint32_t(int32_t(std::floor(std::clamp(x,-1.e7f,1.e7f)/48.f))); };
        return Mix((uint64_t(coord(p.x))<<32)|coord(p.y))^Mix(uint64_t(coord(p.z))+0x3e6e1d09ull);
    }

    // Fixed slot counts bound disk usage. Only the worker touches these files.
    // Slot collisions, truncation and older formats all fall back to regeneration.
    class Disk
    {
        std::filesystem::path root;
        struct Header { uint64_t key=0,checksum=0; Geometry mesh{}; float deviation=0; };
        static uint64_t Checksum(uint64_t key,const Page& page)
        {
            return HashWords(key^std::bit_cast<uint32_t>(page.deviation)^page.mesh.Flags^
                (uint64_t(page.mesh.Vertices)<<32)^page.mesh.Indices,page.words);
        }
        struct Sector { uint64_t cell=0; uint64_t keys[64]{},assets[16]{}; };
        struct SourceHeader
        {
            Geometry mesh{};
            uint32_t profile=0;
            float radius=0;
            Auxiliary aux=Auxiliary::Color;
        };
        static constexpr size_t SourceLimit=256*1024;
        std::filesystem::path SourcePath(uint64_t key) const
        {
            return root/(std::to_string(key%512u)+".source");
        }
        Sector current{};
        unsigned cursor=0,assetCursor=0;
        bool open=false,dirty=false;
        std::filesystem::path Path(uint64_t key,bool sector) const
        {
            return root/(std::to_string(key%(sector?512u:4096u))+(sector?".sector":".page"));
        }
        void Flush()
        {
            if (!dirty) return;
            std::ofstream out(Path(current.cell,true),std::ios::binary);
            out.write(reinterpret_cast<const char*>(&current),sizeof(current));
            dirty=false;
        }
        std::unordered_map<uint64_t,Page> prefetched;
    public:
        explicit Disk(std::filesystem::path folder):root(std::move(folder))
        {
            if (root.empty()) return;
            std::error_code ec;
            std::filesystem::create_directories(root,ec);
            if (ec) root.clear();
        }
        ~Disk() { try { Flush(); } catch (...) {} }
        Page Read(uint64_t key)
        {
            if (root.empty()) return {};
            if (auto node=prefetched.extract(key)) return std::move(node.mapped());
            Header h{};
            std::ifstream in(Path(key,false),std::ios::binary);
            if (!in.read(reinterpret_cast<char*>(&h),sizeof(h)) || key!=h.key ||
                h.mesh.Id || h.mesh.Vertices>PageBytes/12 || h.mesh.Indices>PageBytes/4 || h.mesh.Reserved) return {};
            auto n=GeometryPayload(h.mesh);
            if (!n || n>PageBytes) return {};
            Page p{h.mesh,{},h.deviation};
            p.words.resize(size_t(n/4));
            if (!in.read(reinterpret_cast<char*>(p.words.data()),std::streamsize(n)) ||
                !p.Valid() || Checksum(key,p)!=h.checksum)
                return {};
            return p;
        }
        void Write(uint64_t key,const Page& page)
        {
            if (root.empty() || !page.Valid()) return;
            Header h{key,Checksum(key,page),page.mesh,page.deviation};
            h.mesh.Id=0;
            std::ofstream out(Path(key,false),std::ios::binary);
            out.write(reinterpret_cast<const char*>(&h),sizeof(h));
            out.write(reinterpret_cast<const char*>(page.words.data()),std::streamsize(page.words.size()*4));
        }
        void Select(uint64_t cell)
        {
            if (!open || cell!=current.cell)
            {
                Flush();
                std::ifstream in(Path(cell,true),std::ios::binary);
                if (!in.read(reinterpret_cast<char*>(&current),sizeof(current)) || current.cell!=cell) current={cell};
                open=true;
                cursor=assetCursor=0;
            }
        }
        // Positions and material streams only. World transforms, visibility
        // and material bindings always come from a current placement.
        void Remember(uint64_t cell,uint64_t key,const Source& src)
        {
            if (root.empty() || !key || src.words.size()>SourceLimit/4) return;
            Select(cell);
            for (auto old:current.assets) if (old==key) return;
            SourceHeader h{src.mesh,src.profile,src.bevel,src.auxiliary};
            h.mesh.Id=0;
            std::ofstream out(SourcePath(key),std::ios::binary);
            if (!out.write(reinterpret_cast<const char*>(&h),sizeof(h)) ||
                !out.write(reinterpret_cast<const char*>(src.words.data()),std::streamsize(src.words.size()*4))) return;
            current.assets[assetCursor++%16]=key;
            dirty=true;
        }
        bool LoadSource(uint64_t key,Source& src)
        {
            if (root.empty() || !key) return false;
            SourceHeader h{};
            std::ifstream in(SourcePath(key),std::ios::binary);
            if (!in.read(reinterpret_cast<char*>(&h),sizeof(h)) || h.mesh.Id || h.mesh.Reserved ||
                !h.mesh.Vertices || !h.mesh.Indices || h.mesh.Vertices>65536 ||
                h.mesh.Indices>MaxPages*FacesPerPage*3u || h.profile>4 || !(h.radius>=0 && h.radius<=0.015f) ||
                uint32_t(h.aux)>uint32_t(Auxiliary::UV10Rgb4)) return false;
            const auto bytes=GeometryPayload(h.mesh);
            if (!bytes || bytes>SourceLimit) return false;
            Source candidate{h.mesh,{},h.profile,h.radius,h.aux};
            candidate.words.resize(size_t(bytes/4));
            if (!in.read(reinterpret_cast<char*>(candidate.words.data()),std::streamsize(bytes)) ||
                ContentKey(candidate)!=key) return false;
            src=std::move(candidate);
            return true;
        }
        void Record(uint64_t cell,uint64_t key)
        {
            if (root.empty()) return;
            Select(cell);
            for (auto old:current.keys) if (old==key) return;
            current.keys[cursor++%64]=key;
            dirty=true;
            if (!(cursor%16)) Flush();
        }
        template<class Warm>
        void Predict(uint64_t cell,Warm warm)
        {
            if (root.empty()) return;
            Sector s{};
            std::ifstream in(Path(cell,true),std::ios::binary);
            if (!in.read(reinterpret_cast<char*>(&s),sizeof(s)) || cell!=s.cell) return;
            prefetched.clear();
            for (auto key:s.assets)
            {
                Source src;
                if (LoadSource(key,src)) warm(key,src);
            }
            for (auto key:s.keys)
                if (key)
                {
                    Page p=Read(key);
                    if (p.mesh.Vertices) prefetched.emplace(key,std::move(p));
                }
        }
    };

    // Visit reductions first, then let refinement use unused per-frame work.
    // Persistent tickets are partitioned because a ready page can wait for
    // several frames before the GPU admits it.
    struct PageSchedule
    {
        static constexpr unsigned HoldTicks=12;
        static constexpr unsigned RankLimit=256;
        static constexpr unsigned CoarseLimit=64;
        static bool TicketRoom(bool coarse,unsigned pending,unsigned reductions)
        {
            return coarse ? reductions<16u : pending-reductions<80u;
        }
        static bool CanRequest(bool coarse,unsigned requests) { return requests<(coarse?4u:12u); }
        static bool CanBuild(bool coarse,unsigned builds) { return builds<(coarse?2u:6u); }
        static bool CanLayout(bool coarse,unsigned layouts) { return layouts<(coarse?2u:6u); }
        static bool Stale(unsigned age,bool reclaim)
        {
            return age>=90u || (reclaim && age>HoldTicks);
        }
    };

    struct Ticket
    {
        bool coarse=false;
        Page page;
        std::atomic<bool> ready=false;
    };
    struct Asset
    {
        Source src;
        uint64_t key=0;
        std::vector<Region> bounds;
        bool canRefine=false;
        std::atomic<bool> ready=false;
    };

    class Stream
    {
        struct Work
        {
            std::shared_ptr<Asset> asset;
            std::shared_ptr<Ticket> ticket;
            unsigned part,level;
            uint64_t cell;
        };
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<Work> queue,reductions;
        uint64_t forecast=UINT64_MAX;
        bool predict=false,stop=false;
        std::thread worker;

        template<class Height>
        void Run(const std::filesystem::path& path,Height height)
        {
            Disk disk(path);
            std::deque<std::pair<uint64_t,Topology>> recent;
            auto prepare=[&](uint64_t key,const Source& src)->const Topology* {
                for (const auto& item:recent) if (item.first==key) return &item.second;
                Topology graph;
                if (!graph.Build(src)) return nullptr;
                if (recent.size()==24) recent.pop_front();
                recent.emplace_back(key,std::move(graph));
                return &recent.back().second;
            };
            unsigned served=0,fineStreak=0;
            for (;;)
            {
                Work job{};
                {
                    std::unique_lock lock(mutex);
                    cv.wait(lock,[&]{return stop || predict || !queue.empty() || !reductions.empty();});
                    if (stop) return;
                    if (predict && ((queue.empty() && reductions.empty()) || served>=32))
                    { job.cell=forecast; predict=false; served=0; }
                    else
                    {
                        const bool coarse=!reductions.empty() && (queue.empty() || fineStreak>=3);
                        auto& lane=coarse?reductions:queue;
                        job=std::move(lane.front());
                        lane.pop_front();
                        fineStreak=coarse?0u:(std::min)(3u,fineStreak+1);
                        ++served;
                    }
                }
                // A cancelled request has no remaining consumer.
                if (job.ticket && job.ticket.use_count()==1) continue;
                try
                {
                    if (!job.asset) { disk.Predict(job.cell,prepare); continue; }
                    auto& asset=*job.asset;
                    auto topology=[&]{ return prepare(asset.key,asset.src); };
                    if (!job.ticket)
                    {
                        asset.key=ContentKey(asset.src);
                        if (auto* graph=topology())
                        {
                            asset.canRefine=std::any_of(graph->groups.begin(),graph->groups.end(),
                                [](const auto& group){ return group.region.error>0; });
                            if (asset.canRefine || graph->faces.size()>=32)
                            {
                                for (auto& group:graph->groups) asset.bounds.push_back(group.region);
                                if (job.cell) disk.Remember(job.cell,asset.key,asset.src);
                            }
                        }
                    }
                    else
                    {
                        auto key=PageKey(asset.key,job.part,job.level);
                        auto& page=job.ticket->page;
                        page=disk.Read(key);
                        if (page.mesh.Vertices) ++diskHits;
                        else if (auto* graph=topology())
                        {
                            page=job.level>=3 ? Reduce(*graph,job.level) : graph->Bake(job.part,job.level,[&](V uv){return height(asset.src.profile,uv);},asset.src.profile!=0);
                            if (page.mesh.Vertices) { disk.Write(key,page); ++generated; }
                        }
                        if (page.mesh.Vertices && job.cell) disk.Record(job.cell,key);
                    }
                }
                catch (...)
                {
                    if (job.ticket) job.ticket->page={};
                    else if (job.asset) job.asset->bounds.clear();
                }
                if (job.ticket) job.ticket->ready.store(true,std::memory_order_release);
                else if (job.asset) job.asset->ready.store(true,std::memory_order_release);
            }
        }
    public:
        std::atomic<uint64_t> generated=0,diskHits=0;
        template<class Height>
        Stream(std::filesystem::path path,Height height)
        {
            worker=std::thread([this,path=std::move(path),height] {
                try { Run(path,height); }
                catch (...) { std::lock_guard lock(mutex); stop=true; }
            });
        }
        ~Stream()
        {
            { std::lock_guard lock(mutex); stop=true; }
            cv.notify_one();
            if (worker.joinable()) worker.join();
        }
        bool Request(const std::shared_ptr<Asset>& asset,const std::shared_ptr<Ticket>& ticket={},
            unsigned part=0,unsigned level=0,uint64_t cell=0,bool coarseLayout=false)
        {
            {
                std::lock_guard lock(mutex);
                const bool coarse=coarseLayout || level>=3;
                auto& lane=coarse?reductions:queue;
                if (lane.size()>=(coarse?16u:48u) || stop) return false;
                if (ticket) ticket->coarse=coarse;
                lane.push_back({asset,ticket,part,level,cell});
            }
            cv.notify_one();
            return true;
        }
        void Predict(uint64_t cell)
        {
            {
                std::lock_guard lock(mutex);
                if (forecast==cell) return;
                forecast=cell;
                predict=true;
            }
            cv.notify_one();
        }
    };
}
