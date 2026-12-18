#include "check.hpp"
#include "renderer/geometry_stream.hpp"
#include "helper/dxrbuildplan.hpp"
#include <chrono>
#include <limits>

namespace
{
    namespace D = RenderScene::Detail;
    namespace G = RenderScene::GeometryFlags;

    // Two perpendicular triangles, with independent vertices at the UV seam.
    D::Source Corner()
    {
        D::Source s;
        s.mesh={42,6,6,G::HasUvs|G::Tangents,0};
        for (auto v:std::array<D::V,6>{{{0,0,0},{1,0,0},{0,1,0},{1,0,0},{0,0,0},{0,0,-1}}})
            for (float f:{v.x,v.y,v.z}) s.words.push_back(std::bit_cast<uint32_t>(f));
        s.words.insert(s.words.end(),{0,1,2,3,4,5,0,0x3c00,0x3c000000,0x3c003c00,0x3c000000,0});
        return s;
    }
    float Flat(D::V) { return 0.f; }
    D::V Position(const D::Page& p,unsigned i)
    {
        return {std::bit_cast<float>(p.words[i*3]),std::bit_cast<float>(p.words[i*3+1]),
            std::bit_cast<float>(p.words[i*3+2])};
    }
}

TEST(detail_preserves_narrow_uv_charts_across_levels)
{
    using RenderScene::PackUnitUV;
    using RenderScene::UnitUVChannel;
    CHECK(RenderScene::InUnitUV(0.f,1.f));
    CHECK(!RenderScene::InUnitUV(-0.001f,0.f));
    CHECK(!RenderScene::InUnitUV(0.f,1.001f));
    CHECK(!RenderScene::InUnitUV(std::numeric_limits<float>::quiet_NaN(),0.f));

    // The three columns of a grille all truncate to 0.53466796875 in half precision.
    constexpr float u[]={0.534744f,0.534943f,0.535141f};
    auto s=Corner();
    const auto bytes=RenderScene::GeometryPayload(s.mesh);
    s.mesh.Flags|=G::UnitUV;
    CHECK(RenderScene::GeometryPayload(s.mesh)==bytes);
    auto* uv=s.words.data()+3*s.mesh.Vertices+s.mesh.Indices;
    for (unsigned i=0;i<6;++i) uv[i]=PackUnitUV(u[i%3],i%3==2 ? 0.52458f : 0.51077f);
    CHECK(UnitUVChannel(uv[0])<UnitUVChannel(uv[1]) && UnitUVChannel(uv[1])<UnitUVChannel(uv[2]));
    D::Topology t;
    CHECK(t.Build(s));
    if (t.groups.empty()) return;
    for (unsigned level=0;level<3;++level)
    {
        const auto page=t.Bake(0,level,Flat);
        CHECK(page.Valid() && (page.mesh.Flags&G::UnitUV));
        if (!page.Valid()) return;
        const auto* coords=page.words.data()+3*page.mesh.Vertices+page.mesh.Indices;
        const auto* indices=page.words.data()+3*page.mesh.Vertices;
        for (unsigned j=0;j<page.mesh.Indices;j+=3)
        {
            const auto a=coords[indices[j]],b=coords[indices[j+1]],c=coords[indices[j+2]];
            const float du=UnitUVChannel(b)-UnitUVChannel(a),dv=UnitUVChannel(b>>16)-UnitUVChannel(a>>16);
            const float eu=UnitUVChannel(c)-UnitUVChannel(a),ev=UnitUVChannel(c>>16)-UnitUVChannel(a>>16);
            CHECK(std::abs(du*ev-dv*eu)>1.e-10f);
        }
    }
}

TEST(detail_welds_uv_seams_and_keeps_coplanar_preview)
{
    D::Topology t;
    CHECK(t.Build(Corner()));
    if (t.faces.size()!=2) return;
    CHECK(t.faces[0].neighbour[0]==1 && t.faces[1].neighbour[0]==0);
    CHECK(t.groups.size()==1);
    auto low=t.Bake(0,0,Flat), preview=t.Bake(0,1,Flat), nearPage=t.Bake(0,2,Flat);
    CHECK(low.Valid() && preview.Valid() && nearPage.Valid());
    CHECK(low.mesh.Indices==6 && preview.mesh.Indices>low.mesh.Indices);
    CHECK(nearPage.mesh.Indices>preview.mesh.Indices);
    CHECK(t.groups[0].region.bands);
    CHECK(low.deviation==0.f && preview.deviation==0.f);
    CHECK(std::abs(nearPage.deviation-0.005f*0.42f/std::sqrt(2.f))<0.00001f);
    for (unsigned i=0;i<preview.mesh.Vertices;++i)
    {
        auto v=Position(preview,i);
        CHECK(v.y==0.f || v.z==0.f);
    }
    unsigned shared=0;
    for (unsigned i=0;i<nearPage.mesh.Vertices;++i)
    {
        auto v=Position(nearPage,i);
        if (std::abs(v.x-0.5f)<0.00001f && v.y>0.0005f && v.z< -0.0005f)
        {
            CHECK(std::abs(v.y+v.z)<0.00001f);
            ++shared;
        }
    }
    CHECK(shared==2);
}

TEST(detail_avoids_tessellating_unchanged_faces_and_measures_relief)
{
    auto src=Corner();
    // Unfold the second triangle into the first one's plane.
    src.words[16]=std::bit_cast<uint32_t>(-1.f);
    src.words[17]=0;
    D::Topology t;
    CHECK(t.Build(src));
    if (t.groups.empty()) return;
    CHECK(!t.groups[0].region.bands && t.groups[0].region.error==0.f);
    auto low=t.Bake(0,0,Flat);
    auto preview=t.Bake(0,1,Flat);
    auto nearPage=t.Bake(0,2,Flat,false);
    CHECK(low.Valid() && preview.words==low.words && nearPage.words==low.words);
    src.profile=1;
    CHECK(t.Build(src));
    if (t.groups.empty()) return;
    CHECK(t.groups[0].region.error>0);
    auto bumped=t.Bake(0,2,[](D::V){return -0.003f;});
    CHECK(bumped.Valid() && bumped.mesh.Indices>low.mesh.Indices);
    CHECK(std::abs(bumped.deviation-0.003f)<0.00001f);
}

TEST(detail_keeps_a_shallow_fold_above_the_wall_decal)
{
    // A flat centre with raised outer edges. Smoothing across either seam
    // can push the centre through a layer just 1 mm behind the paper.
    D::Source src;
    src.mesh={42,8,18,G::HasUvs,0};
    for (unsigned x=0;x<4;++x)
        for (float y:{0.f,0.6f})
            for (float v:{float(x)*0.25f,y,x==0 || x==3 ? 0.03f : 0.f})
                src.words.push_back(std::bit_cast<uint32_t>(v));
    src.words.insert(src.words.end(),{0,2,1,1,2,3,2,4,3,3,4,5,4,6,5,5,6,7});
    src.words.resize(src.words.size()+8);
    D::Topology t;
    CHECK(t.Build(src));
    if (t.groups.empty()) return;
    CHECK(t.groups[0].region.error==0.f);
    auto low=t.Bake(0,0,Flat);
    auto high=t.Bake(0,2,Flat);
    CHECK(high.Valid() && high.words==low.words && high.deviation==0.f);

    // Reusing the topology for a solid must restore edge rounding.
    CHECK(t.Build(Corner()));
    CHECK(!t.groups.empty() && t.groups[0].region.bands);
}

TEST(detail_page_budget_leaves_room_for_base_meshes)
{
    constexpr uint64_t mib=1ull<<20;
    CHECK(D::PageBudget(1024*mib,0)==64*mib);
    CHECK(D::PageBudget(400*mib,0)==40*mib);
    CHECK(D::PageBudget(400*mib,270*mib)==10*mib);
    CHECK(D::PageBudget(400*mib,280*mib)==0);
    CHECK(D::PageBudget(400*mib,320*mib)==0);
}

TEST(detail_reserves_complete_covers_and_shares_blas)
{
    D::CoverBudget admission{300,6};
    CHECK(admission.Reserve(200,2));
    CHECK(!admission.Reserve(101,2));
    CHECK(!admission.Reserve(100,5));
    CHECK(admission.remaining==100 && admission.room==4);
    CHECK(admission.Reserve(0,2));
    CHECK(admission.Reserve(100,2));
    CHECK(!admission.Reserve(0,1));
}

TEST(detail_does_not_bridge_unmatched_or_nonmanifold_edges)
{
    auto s=Corner();
    s.words.insert(s.words.begin()+24,{0,1,2});
    s.mesh.Indices+=3;
    D::Topology t;
    CHECK(t.Build(s));
    for (const auto& face:t.faces) CHECK(face.neighbour[0]<0);
    if (t.faces.empty()) return;
    CHECK(t.MakePatch(t.faces[0]).band[0].width==0.f);
    CHECK(!t.Bake(1,2,Flat).Valid());
    CHECK(!t.Bake(0,3,Flat).Valid());
}

TEST(detail_pages_lock_the_boundary_between_independent_lods)
{
    D::Topology t;
    CHECK(t.Build(Corner()));
    if (t.faces.size()!=2) return;
    t.faces[1].group=1;
    t.groups[0].faces.resize(1);
    t.groups.emplace_back().faces.push_back(1);
    CHECK(t.MakePatch(t.faces[0]).band[0].width==0.f);
    auto a=t.Bake(0,2,[](D::V){return 0.003f;});
    auto b=t.Bake(1,0,Flat);
    CHECK(a.Valid() && b.Valid());
    if (!a.Valid() || !b.Valid()) return;
    CHECK(D::Length(Position(a,0)-Position(b,1))==0.f);
    CHECK(D::Length(Position(a,1)-Position(b,0))==0.f);
    bool relief=false;
    for (unsigned i=0;i<a.mesh.Vertices;++i)
    {
        auto p=Position(a,i);
        CHECK(p.z>=0 && p.z<=0.00301f);
        relief|=p.z>0.002f;
    }
    CHECK(relief);
}

TEST(detail_payload_rejects_bad_indices_and_dynamic_or_invalid_geometry)
{
    auto s=Corner();
    s.words[18]=6;
    CHECK(!D::Topology{}.Build(s));
    s=Corner();
    s.words[0]=std::bit_cast<uint32_t>((std::numeric_limits<float>::quiet_NaN)());
    CHECK(!D::Topology{}.Build(s));
    s=Corner();
    s.mesh.Flags|=G::Dynamic;
    CHECK(!D::Topology{}.Build(s));
    s=Corner();
    s.mesh.Flags|=G::Cutout;
    CHECK(!D::Topology{}.Build(s));
    s=Corner();
    s.words.pop_back();
    CHECK(!D::Topology{}.Build(s));
}

TEST(detail_auxiliary_uv_and_tint_are_interpolated_per_channel)
{
    D::V mid{0.5f,0.5f,0.f};
    auto uv=D::InterpolateAux(D::Auxiliary::SecondUV,mid,0x3c00,0x3c000000,0);
    CHECK(uv==0x38003800u);
    auto mix=D::InterpolateAux(D::Auxiliary::UV10Rgb4,mid,0x00f003ffu,0xff0ffc00u,0);
    CHECK((mix&1023u)==512u && ((mix>>10)&1023u)==512u);
    CHECK((mix>>20)==0x888u);
    CHECK(D::InterpolateAux(D::Auxiliary::Color,mid,0xff00ff00u,0x00ff00ffu,0)==0x80808080u);
}

TEST(detail_cache_excludes_session_handles_but_tracks_material_and_geometry)
{
    auto src=Corner();
    auto key=D::ContentKey(src);
    src.mesh.Id=1234;
    CHECK(key==D::ContentKey(src));
    src.profile=2;
    CHECK(key!=D::ContentKey(src));
    src.profile=0;
    src.words[0]^=1;
    CHECK(key!=D::ContentKey(src));
    CHECK(D::PageKey(key,0,1)!=D::PageKey(key,0,2));
    CHECK(D::PageKey(key,0,1)!=D::PageKey(key,1,1));
}

TEST(detail_hybrid_reduces_only_distant_background_displacement)
{
    D::View view;
    view.Update({},0.f,540.f,true);
    RenderScene::Instance inst{};
    for (unsigned i=0;i<3;++i) inst.Transform[i][i]=1.f;
    inst.Transform[0][3]=7.f;
    D::Region r{{},0.25f,0.012f,true};
    unsigned reduced=0;
    CHECK(view.Level(inst,r,2,0)==2u);
    CHECK(view.Level(inst,r,2,0,true,0.001f,&reduced)==1u);
    CHECK(reduced==1u);
    CHECK(view.Level(inst,r,4,0,true,0.001f)==2u);
    CHECK(view.Level(inst,r,3,0,true,0.001f)==2u);
    CHECK(view.Level(inst,r,2,0,false,0.001f)==2u);
    inst.Transform[0][3]=3.f;
    CHECK(view.Level(inst,r,0,0,true,0.f)==2u);
}

TEST(detail_prediction_resets_on_cuts_and_uses_projected_error)
{
    D::View view;
    view.Update({},0.f,540.f,true);
    view.Update({2,0,0},0.1f,540.f,false);
    CHECK(view.ahead.x>2.f && view.ahead.x<63.f);
    view.Update({100,0,0},0.1f,540.f,false);
    CHECK(view.ahead.x==100.f);
    RenderScene::Instance inst{};
    for (unsigned i=0;i<3;++i) inst.Transform[i][i]=1.f;
    inst.Transform[0][3]=102.f;
    D::Region r{{},0.25f,0.005f};
    CHECK(view.Level(inst,r,4,0)==2);
    inst.Transform[0][3]=107.f;
    CHECK(view.Level(inst,r,4,0)==1);
    CHECK(view.Level(inst,r,4,2)==2);
    inst.Transform[0][3]=160.f;
    CHECK(view.Level(inst,r,4,2)==0);
    view.Update({161,0,0},0.1f,540.f,true);
    CHECK(view.ahead.x==161.f);
}

TEST(detail_feedback_prioritizes_camera_then_specular_and_preserves_compact_tlas)
{
    D::Feedback feedback;
    CHECK(feedback.Priority(0)==0);
    feedback.bits[3][0]=1;
    CHECK(feedback.Priority(0)==1);
    feedback.bits[1][0]=1;
    CHECK(feedback.Priority(0)==3);
    feedback.bits[0][0]=1;
    CHECK(feedback.Priority(0)==4);
    using Plan=DxrScene::TopPlan;
    CHECK(Plan::Lists(32)==Plan::World);
    CHECK(Plan::Lists(33)==(Plan::World|Plan::Shadows));
}

TEST(detail_disk_cache_rejects_corruption_and_slot_collisions)
{
    namespace fs=std::filesystem;
    const auto root=fs::temp_directory_path()/("render-page-test-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!fs::create_directory(root)) { CHECK(false); return; }
    {
        D::Topology t;
        CHECK(t.Build(Corner()));
        auto page=t.Bake(0,2,Flat);
        D::Disk disk(root);
        disk.Write(12,page);
        auto cached=disk.Read(12);
        CHECK(cached.Valid() && cached.deviation==page.deviation && cached.deviation>0);
        cached.deviation=(std::numeric_limits<float>::quiet_NaN)();
        CHECK(!cached.Valid());
        CHECK(!disk.Read(4108).Valid());
        fs::resize_file(root/"12.page",10);
        CHECK(!disk.Read(12).Valid());
        auto src=Corner();
        disk.Remember(123,D::ContentKey(src),src);
    }
    {
        D::Disk disk(root);
        unsigned loaded=0;
        disk.Predict(123,[&](uint64_t key,const D::Source& src) {
            CHECK(key==D::ContentKey(Corner()));
            CHECK(src.mesh.Id==0);
            CHECK(src.words==Corner().words);
            ++loaded;
        });
        CHECK(loaded==1);
        disk.Predict(635,[&](auto,auto&){ ++loaded; });
        CHECK(loaded==1);
    }
    fs::remove_all(root);
}

TEST(detail_whole_mesh_reduction_locks_open_edges_and_keeps_winding)
{
    D::Source source;
    constexpr unsigned side=13;
    for (unsigned y=0;y<side;++y)
        for (unsigned x=0;x<side;++x)
            for (float v:{float(x),float(y),0.f}) source.words.push_back(std::bit_cast<uint32_t>(v));
    for (unsigned y=0;y+1<side;++y)
        for (unsigned x=0;x+1<side;++x)
        {
            unsigned i=y*side+x;
            source.words.insert(source.words.end(),{i,i+1,i+side,i+1,i+1+side,i+side});
        }
    source.mesh={45,side*side,6*(side-1)*(side-1),0,0};
    D::Topology mesh;
    CHECK(mesh.Build(source));
    unsigned previous=source.mesh.Indices;
    for (unsigned level:{3u,4u,5u})
    {
        auto page=D::Reduce(mesh,level);
        CHECK(page.Valid());
        if (!page.Valid()) return;
        CHECK(page.mesh.Indices<source.mesh.Indices && page.mesh.Indices<=previous);
        CHECK(page.deviation==0.f);
        previous=page.mesh.Indices;
        unsigned edges=0;
        for (unsigned i=0;i<page.mesh.Vertices;++i)
        {
            auto v=Position(page,i);
            edges+=v.x==0 || v.y==0 || v.x==side-1 || v.y==side-1;
        }
        CHECK(edges==4*(side-1));
        const auto* indices=page.words.data()+3*page.mesh.Vertices;
        float area=0;
        for (unsigned i=0;i<page.mesh.Indices;i+=3)
        {
            auto a=Position(page,indices[i]),b=Position(page,indices[i+1]),c=Position(page,indices[i+2]);
            float twice=D::Cross(b-a,c-a).z;
            CHECK(twice>0);
            area+=twice*0.5f;
        }
        CHECK(area==float((side-1)*(side-1)));
    }
    CHECK(!D::Reduce(mesh,2).Valid());
    CHECK(D::PageKey(123,0,3)!=D::PageKey(123,1,0));
    CHECK(D::PageKey(123,0,5)!=D::PageKey(123,0,4));
}

TEST(detail_schedule_reserves_both_lanes_and_shares_unused_frame_work)
{
    using S=D::PageSchedule;
    CHECK(S::CoarseLimit<S::RankLimit);
    CHECK(!S::TicketRoom(false,80,0));
    CHECK(S::TicketRoom(true,80,0));
    CHECK(!S::TicketRoom(true,16,16));
    CHECK(S::TicketRoom(false,16,16));
    CHECK(!S::TicketRoom(true,96,16));
    CHECK(!S::TicketRoom(false,96,16));
    for (unsigned available=0;available<=12;++available)
    {
        unsigned requests=0,builds=0,layouts=0;
        for (bool coarse : {true,false})
        {
            while (S::CanRequest(coarse,requests) && (!coarse || requests<available)) ++requests;
            while (S::CanBuild(coarse,builds) && (!coarse || builds<available)) ++builds;
            while (S::CanLayout(coarse,layouts) && (!coarse || layouts<available)) ++layouts;
            if (coarse)
            {
                CHECK(requests==(std::min)(4u,available));
                CHECK(builds==(std::min)(2u,available));
                CHECK(layouts==(std::min)(2u,available));
            }
        }
        CHECK(requests==12 && builds==6 && layouts==6);
    }
}

TEST(detail_reclaim_preserves_pages_across_static_selection)
{
    using S=D::PageSchedule;
    CHECK(!S::Stale(S::HoldTicks,true));
    CHECK(S::Stale(S::HoldTicks+1,true));
    CHECK(!S::Stale(89,false));
    CHECK(S::Stale(90,false));
}

TEST(detail_placement_feedback_and_budget_hysteresis)
{
    D::Feedback feedback{};
    feedback.raster[2][1]=1;
    CHECK(feedback.Hidden(32)==2);
    feedback.raster[1][1]=1;
    CHECK(feedback.Hidden(32)==1);
    feedback.raster[0][1]=1;
    CHECK(feedback.Hidden(32)==0);
    feedback.bits[0][0]=feedback.bits[1][0]=1;
    CHECK(feedback.Priority(0,true)==3 && feedback.Priority(0)==4);
    RenderScene::Instance inst{};
    inst.Id=38;
    auto first=D::Placement(inst);
    inst.Transform[1][3]=10;
    CHECK(first!=D::Placement(inst));
    D::DetailControl control;
    CHECK(control.Coarse(300.f,0,0)==0);
    CHECK(control.Coarse(300.f,1,0)==3);
    CHECK(control.Coarse(8.f,1,3)==0);
    CHECK(control.Coarse(8.f,2,1)==5);
    for (unsigned i=0;i<5;++i) control.Observe(0.9f,false);
    CHECK(control.scale==1.f);
    control.Observe(0.9f,false);
    float hot=control.scale;
    CHECK(hot>1.f);
    for (unsigned i=0;i<20;++i) control.Observe(0.6f,false);
    CHECK(control.scale<hot && control.scale>=1.f);
    control.fixed=8.f;
    control.Observe(0.98f,true);
    CHECK(control.scale==8.f);
}
