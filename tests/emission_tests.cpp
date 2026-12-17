#include "check.hpp"
#include "helper/dxremissionhistory.hpp"
#include <limits>

namespace
{
    namespace Control = RenderScene::EmissionControl;
    RenderScene::Instance Emitter(uint64_t id, uint32_t row, uint32_t owner = 42)
    {
        RenderScene::Instance item{};
        item.Id = id;
        item.Owner = owner;
        item.DiffuseTextureSlot = 5;
        item.Flags = RenderScene::MaterialTraits::Emissive;
        item.Reserved = std::bit_cast<uint32_t>(2.f);
        CHECK(Control::Bind(item,row));
        return item;
    }

    struct History
    {
        DxrScene::EmissionControls inputs;
        RenderScene::FrameData frame{};
        DxrScene::EmissionRows previous{};
        DxrScene::EmissionMap mapping{};
        void Submit(bool valid = true)
        {
            DxrScene::MapEmissionControls(inputs,frame.Fx,valid,previous,mapping);
        }
    };
}

TEST(emission_control_rejects_bad_rows_and_keeps_previous_gains)
{
    History h;
    auto item = Emitter(1,64);
    CHECK(!Control::Bind(item,65) && !Control::Bind(item,0));
    CHECK(Control::Row(item) == 64);
    RenderScene::Instance plain{};
    CHECK(!Control::Bind(plain,1));
    Control::Gains gains{};
    gains[0] = 4;
    CHECK(Control::Set(h.frame,64,gains,2));
    gains[0] = 1;
    gains[14] = std::numeric_limits<float>::infinity();
    CHECK(!Control::Set(h.frame,64,gains));
    CHECK(h.frame.Fx.Dimmers[63][0] == 4 && h.frame.Fx.Dimmers[63][15] == 2);
}

TEST(emission_history_tracks_reordered_rows_and_parts)
{
    History h;
    h.inputs.Add(Emitter(1,64),7,true);
    h.inputs.Add(Emitter(2,64),8,true);
    h.Submit(false);
    h.inputs.Begin(false);
    h.inputs.Add(Emitter(2,2),8,true);
    h.inputs.Add(Emitter(1,2),7,true);
    Control::Gains gains{};
    gains[14] = 3;
    CHECK(Control::Set(h.frame,2,gains));
    h.Submit();
    CHECK(h.mapping[1] == ((64u<<16) | (1u<<14)));
    h.Submit(false);
    CHECK(!h.mapping[1]);
}

TEST(emission_history_tracks_static_members_and_texture_contents)
{
    History h;
    h.inputs.Add(Emitter(1,1),2,false);
    h.inputs.Add(Emitter(2,1),3,true);
    h.Submit();
    h.inputs.Begin(true);
    h.inputs.Add(Emitter(2,1),3,true);
    h.Submit();
    CHECK(h.mapping[0] == (1u<<16));
    h.inputs.Begin(false);
    h.inputs.Add(Emitter(1,1),4,false);
    h.inputs.Add(Emitter(2,1),3,true);
    h.Submit();
    CHECK(!h.mapping[0]);
    h.inputs.Begin(true);
    h.Submit();
    CHECK(!h.mapping[0]);
}

TEST(emission_history_rejects_duplicate_rows_and_mixed_owners)
{
    History h;
    h.inputs.Add(Emitter(1,1),2,true);
    h.Submit();
    h.inputs.Add(Emitter(1,2),2,true);
    h.Submit();
    CHECK(!h.mapping[0] && !h.mapping[1]);
    h.inputs.Begin(true);
    h.inputs.Add(Emitter(1,1),2,true);
    h.Submit();
    CHECK(!h.mapping[0]);
    h.inputs.Add(Emitter(2,1,77),2,true);
    h.Submit();
    h.Submit();
    CHECK(!h.mapping[0]);
}

TEST(emission_history_invalidates_fallback_gain_only_where_used)
{
    History h;
    auto item = Emitter(1,1);
    item.Reserved = std::bit_cast<uint32_t>(-1.f);
    h.inputs.Add(item,2,true);
    h.inputs.Add(Emitter(2,2),2,true);
    h.Submit();
    h.frame.Fx.Dimmers[0][15] = h.frame.Fx.Dimmers[1][15] = 1.f;
    h.Submit();
    CHECK(!h.mapping[0] && h.mapping[1] == (2u<<16));
}
