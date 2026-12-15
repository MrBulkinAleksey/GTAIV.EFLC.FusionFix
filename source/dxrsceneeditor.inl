// Included in the scene module. Only immutable rule sets cross the render/game boundary.
struct SceneRule
{
    float position[3]{}, radius = 0, gain = 1;
    int model = -1, start = 0, end = 0;
    uint32_t key = 0, family = 0;
    bool hide = false, dry = false, removeBake = false, edited = false;

    bool Active(int hour) const
    {
        if (start == end) return true;
        return start < end ? hour >= start && hour < end : hour >= start || hour < end;
    }
    bool Contains(float x, float y, float z) const
    {
        x -= position[0]; y -= position[1]; z -= position[2];
        return x*x+y*y+z*z <= radius*radius;
    }
};
using SceneRules = std::vector<SceneRule>;
std::atomic<std::shared_ptr<const SceneRules>> sceneRules;
std::mutex editorMutex;
Protocol::AreaEmitter editedLights[8]{};
uint32_t editSerial = 0;
std::atomic<bool> editorActive{false};

void ReadSceneRules(CIniReader& reader)
{
    auto rules = std::make_shared<SceneRules>();
    for (unsigned i=1;i<=64;++i)
    {
        const auto section = std::format("DXRZONE{}",i);
        const auto* name = section.c_str();
        SceneRule rule;
        rule.radius = reader.ReadFloat(name,"Radius",0.f);
        if (!(rule.radius > 0 && rule.radius <= 2000)) continue;
        for (int j=0;j<3;++j) rule.position[j]=reader.ReadFloat(name,j==0?"X":j==1?"Y":"Z",0.f);
        rule.model = reader.ReadInteger(name,"Model",-1);
        rule.start = std::clamp(reader.ReadInteger(name,"StartHour",0),0,23);
        rule.end = std::clamp(reader.ReadInteger(name,"EndHour",0),0,23);
        rule.gain = reader.ReadFloat(name,"Gain",1.f);
        if (!(rule.gain >= 0 && rule.gain <= 16)) continue;
        rule.family=uint32_t(std::clamp(reader.ReadInteger(name,"Family",0),0,5));
        rule.edited = reader.ReadInteger(name,"Editor",0)==1;
        rule.hide = reader.ReadInteger(name,"Hide",0)!=0;
        rule.dry = reader.ReadInteger(name,"Dry",0)!=0;
        rule.removeBake = reader.ReadInteger(name,"RemoveBake",0)!=0;
        const auto label = reader.ReadString(name,"CutLight","");
        if (!label.empty()) rule.key=1u+NameKey(label.c_str())%0xffffffu;
        rules->push_back(rule);
    }
    sceneRules.store(rules);
    std::lock_guard lock(editorMutex);
    ++editSerial;
}

struct PickView
{
    float projection[4][4]{};
    Protocol::Light lights[Protocol::MaxLights]{};
    unsigned count=0;
};
PickView pickView;

void ApplyLightRules(Protocol::FrameData& frame, std::vector<Protocol::Light>& lights)
{
    const auto rules=sceneRules.load();
    if (rules && !rules->empty())
    {
        const int hour=CClock::ms_nGameClockHours ? CClock::GetHours() : 0;
        for (const auto& r:*rules)
        {
            if (r.model>=0 || !r.Active(hour)) continue;
            for (auto& l:lights)
            {
                if (r.key && (!(l.Flags & Protocol::LightFlags::Cinematic) || l.Pad[0]!=float(r.key))) continue;
                if (r.Contains(l.Position[0],l.Position[1],l.Position[2]))
                    for (auto& c:l.Color) c=(std::min)(c*r.gain,65504.f);
            }
        }
        std::erase_if(lights,[](const auto& l){ return l.Color[0]==0 && l.Color[1]==0 && l.Color[2]==0; });
    }
    if (editorActive.load())
    {
        std::lock_guard lock(editorMutex);
        std::memcpy(pickView.projection,frame.WorldToClip,sizeof(pickView.projection));
        pickView.count=uint32_t((std::min)(lights.size(),size_t(Protocol::MaxLights)));
        std::copy_n(lights.begin(),pickView.count,pickView.lights);
    }
}

void SceneEditor()
{
    static bool keys[256]{};
    auto pressed=[](int vk) {
        const bool down=(GetAsyncKeyState(vk)&0x8000)!=0;
        const bool edge=down && !keys[vk];
        keys[vk]=down;
        return edge;
    };
    const bool cycleKey = pressed(VK_F1);
    const bool sceneKey = pressed(VK_F2);
    const bool editorKey = pressed(VK_F4);
    if (!sceneKey && !cycleKey && !editorKey && !editorActive.load()) return;
    DWORD process=0;
    GetWindowThreadProcessId(GetForegroundWindow(),&process);
    if (process!=GetCurrentProcessId()) return;
    if ((sceneKey || cycleKey || editorKey) && (GetAsyncKeyState(VK_CONTROL)&0x8000) && (GetAsyncKeyState(VK_SHIFT)&0x8000))
    {
        if (sceneKey || cycleKey)
        {
            auto& view = Upscaler::RayReflectionView;
            const auto current = view.load();
            if (sceneKey && (GetAsyncKeyState(VK_MENU)&0x8000))
                view.store(current >= Protocol::RasterView ? 0u : 21u);
            else if (sceneKey) view.store(current >= Protocol::SceneView ? 0u : Protocol::SceneView);
            else if (current < Protocol::SceneView) view.store(Protocol::SceneView + 1u);
            else view.store(current == Protocol::RasterView - 1u ? Protocol::SceneView :
                current == Protocol::LastSceneView ? Protocol::RasterView : current + 1u);
        }
        if (editorKey) editorActive.store(!editorActive.load());
    }
    if (!editorActive.load()) return;
    static SceneRule selected;
    static std::string status;
    static bool dirty=false;
    static bool valid=false, material=false;
    static std::shared_ptr<const SceneRules> applied;
    if (applied && applied!=sceneRules.load()) { applied.reset(); valid=false; status.clear(); }
    if (pressed(VK_TAB)) { material=!material; valid=dirty=false; status.clear(); }
    if (pressed(VK_BACK) && applied)
    {
        CIniReader reader("");
        ReadSceneRules(reader);
        status.clear();
        applied.reset();
        valid=false;
    }
    if (pressed(VK_MBUTTON) || pressed(VK_RETURN))
    {
        dirty=false;
        status.clear();
        PickView view;
        {
            std::lock_guard lock(editorMutex);
            view=pickView;
        }
        float best=0.16f;
        valid=false;
        auto consider=[&](float x,float y,float z,int model) {
            const auto clip=[&](int row) {
                const auto& m=view.projection[row];
                return x*m[0]+y*m[1]+z*m[2]+m[3];
            };
            const float w=clip(3);
            if (!(w>0.1f && w<150.f)) return;
            const float u=clip(0)/w,v=clip(1)/w;
            const float score=u*u+v*v+w*0.00005f;
            if (!(score<best)) return;
            best=score;
            selected={{x,y,z},0.5f,1.f,model};
            selected.edited=true;
            valid=true;
        };
        if (material)
        {
            if (auto s=published.load())
                for (size_t i=0;i<s->Size();++i)
                {
                    const auto& inst=s->At(i);
                    if (!(inst.flags & (Protocol::InstanceFlags::Building|Protocol::InstanceFlags::Object))) continue;
                    const auto& m=inst.objectToWorld;
                    consider(m[0][3],m[1][3],m[2][3],inst.modelIndex);
                }
        }
        else for (unsigned i=0;i<view.count;++i)
        {
            const auto& p=view.lights[i].Position;
            consider(p[0],p[1],p[2],-1);
        }
        if (valid)
        {
            const auto current=sceneRules.load();
            for (const auto& r:*current)
                if (r.edited && r.model==selected.model &&
                    r.Contains(selected.position[0],selected.position[1],selected.position[2]))
                {
                    selected=r;
                    break;
                }
        }
    }
    if (valid)
    {
        bool change=false;
        if (material)
        {
            if (pressed('M')) { selected.family=(selected.family+1)%6; change=true; }
            if (pressed('H')) { selected.hide=!selected.hide; change=true; }
            if (pressed('D')) { selected.dry=!selected.dry; change=true; }
            if (pressed('B')) { selected.removeBake=!selected.removeBake; change=true; }
        }
        else
        {
            int step=int(pressed(VK_ADD))-int(pressed(VK_SUBTRACT));
            if (step) { selected.gain=std::clamp(selected.gain+step*0.25f,0.f,8.f); change=true; }
        }
        if (change)
        {
            dirty=true;
            status.clear();
            auto current=sceneRules.load();
            auto next=std::make_shared<SceneRules>(*current);
            std::erase_if(*next,[&](const auto& r) {
                return r.edited && r.model==selected.model && !r.key &&
                    r.Contains(selected.position[0],selected.position[1],selected.position[2]);
            });
            next->push_back(selected);
            applied=next;
            sceneRules.store(next);
            std::lock_guard lock(editorMutex);
            ++editSerial;
        }
    }
    if (valid && dirty && pressed(VK_INSERT))
    {
        // Reuse a matching editor section. Preserve manually authored rules.
        CIniReader ini("");
        status="No free zone";
        std::string section;
        for (int i=2;i<=64;++i)
        {
            const auto name=std::format("DXRZONE{}",i);
            if (ini.ReadInteger(name.c_str(),"Editor",0)==1 && ini.ReadInteger(name.c_str(),"Model",-2)==selected.model &&
                selected.Contains(ini.ReadFloat(name.c_str(),"X",1.e6f),ini.ReadFloat(name.c_str(),"Y",1.e6f),ini.ReadFloat(name.c_str(),"Z",1.e6f)))
            {
                section=name;
                break;
            }
            if (!section.empty()) continue;
            bool used=false;
            for (auto k:{"Radius","Model","X","Y","Z","StartHour","EndHour","Gain","CutLight","Hide","Dry","RemoveBake","Editor","Family"})
                if (!ini.ReadString(name,k,"").empty()) { used=true; break; }
            if (!used) section=name;
        }
        if (!section.empty())
        {
            const auto write=[&](const char* key,auto value) { ini.WriteString(section,key,std::format("{}",value),true); };
            write("Editor",1); write("Family",selected.family);
            write("X",selected.position[0]); write("Y",selected.position[1]); write("Z",selected.position[2]);
            write("Model",selected.model); write("Gain",selected.gain);
            write("Hide",int(selected.hide)); write("Dry",int(selected.dry)); write("RemoveBake",int(selected.removeBake));
            write("Radius",selected.radius);
            CIniReader check("");
            const bool saved=check.ReadInteger(section.c_str(),"Editor",0)==1 && check.ReadFloat(section.c_str(),"Radius",0)>0;
            status=saved ? section : "Save failed";
            dirty=!saved;
        }
    }
    char literal[]="STRING";
    auto line=[&](float y,std::string text) {
        Natives::SetTextFont(0);
        Natives::SetTextScale(0.28f,0.32f);
        Natives::SetTextColour(245,245,245,255);
        Natives::DisplayTextWithLiteralString(0.04f,y,literal,text.data());
    };
    Natives::DrawRect(0.5f,0.5f,0.005f,0.008f,255,190,20,255);
    Natives::DrawRect(0.32f,0.13f,0.58f,0.11f,0,0,0,185);
    line(0.08f,"DXR  Tab mode  MMB/Enter pick  Ins save  Backspace reset");
    constexpr const char* families[]={"auto","metal","masonry","fabric","plastic","road"};
    line(0.11f,material ? std::format("M {}   H hide   D dry   B remove bake",families[selected.family]) :
        std::string("Light   Num +/- intensity"));
    if (!status.empty()) line(0.18f,status);
    if (valid) line(0.14f,std::format("{}   {:.1f} {:.1f} {:.1f}   x{:.2f} {}{}{}",selected.model,
        selected.position[0],selected.position[1],selected.position[2],selected.gain,
        selected.hide?"Hidden ":"",selected.dry?"Dry ":"",selected.removeBake?"Debake":""));
}
