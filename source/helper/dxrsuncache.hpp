#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>

namespace DxrReflections
{
    // One projection per cascade, shared by its cached and animated layers.
    // XY are snapped in the light basis. Keep Z fixed while scrolling so
    // depths in the old part of a static tile still have the same meaning.
    struct SunProjection
    {
        float right[4]{},up[4]{},axis[4]{};
        uint32_t wrap[4]{};
    };
    static_assert(sizeof(SunProjection)==64);

    struct SunCache
    {
        static constexpr unsigned Count=5, Width=4096, Height=7168;
        struct Rect { unsigned x,y,size; };
        static constexpr Rect Address(unsigned layer)
        {
            // Static 0..4, moving 5..9. Lamps occupy [0,3072) x [4096,7168).
            constexpr Rect layout[]={
                {0,0,2048},{2048,0,2048},{0,2048,1536},{3072,2048,1024},{0,3584,512},
                {1536,2048,1536},{3072,3072,1024},{3072,4096,768},{3072,4864,512},{3072,5376,256}};
            return layout[layer];
        }
        static constexpr float Extent(unsigned i)
        {
            // Leave room for filtering and blending at the 12/40/100/250/600 m boundaries.
            constexpr float extent[]={14,44,110,275,660};
            return extent[i];
        }
        // The depth pass consumes only positions, indices and a negative
        // depth tag for cutouts. A material or coverage upload cannot move
        // the silhouette. Match the raster packet, including detail pages.
        struct Caster
        {
            float center[3]{}, radius2=0;
            uint32_t key=0;
            Caster(uint64_t mesh,uint32_t indices,bool cutout,const float (&matrix)[3][4],
                const float* low,const float* high)
            {
                key=2166136261u;
                auto add=[&](uint32_t x){ key=(key^x)*16777619u; };
                add(uint32_t(mesh)); add(uint32_t(mesh>>32)); add(indices); add(uint32_t(cutout));
                for (int i=0;i<3;++i)
                {
                    float halfSize=0;
                    center[i]=matrix[i][3];
                    for (int j=0;j<3;++j)
                    {
                        center[i]+=matrix[i][j]*(low[j]+high[j])*0.5f;
                        halfSize+=std::abs(matrix[i][j]*(high[j]-low[j]))*0.5f;
                    }
                    radius2+=halfSize*halfSize;
                    for (float v:matrix[i]) add(std::bit_cast<uint32_t>(v));
                    add(std::bit_cast<uint32_t>(low[i]));
                    add(std::bit_cast<uint32_t>(high[i]));
                }
            }
            void Accumulate(const float* anchor,const float* sun,uint32_t* keys) const
            {
                float d2=0,z=0;
                for (int i=0;i<3;++i)
                {
                    float d=center[i]-anchor[i];
                    d2+=d*d;
                    z+=d*sun[i];
                }
                // Circumscribe the square plus scroll slack, a 16 m cell
                // and axis drift. Preserve distant casters along the light.
                const float radial2=d2-z*z;
                const float radius=std::sqrt(radius2);
                for (unsigned i=0;i<Count;++i)
                {
                    const float texel=2.f*Extent(i)/float(Address(i).size);
                    if (i>=2 && radius2<0.09f*texel*texel) continue;
                    const float reach=1.6f*Extent(i)+32.f+radius;
                    if (radial2<=reach*reach) keys[i]+=key;
                }
            }
        };
        struct Region { int left,top,right,bottom,dx,dy; };
        struct Update
        {
            Region regions[8]{};
            unsigned count=0, pixels=0;
            // Cut the exposed logical rectangle at each toroidal seam.
            // One indirect caster list is reused across all scissor rectangles.
            void Add(int x0,int y0,int x1,int y1,int size,int ox,int oy)
            {
                for (int dy=oy-size;dy<=oy;dy+=size)
                    for (int dx=ox-size;dx<=ox;dx+=size)
                    {
                        const int l=(std::max)(0,x0+dx),t=(std::max)(0,y0+dy);
                        const int r=(std::min)(size,x1+dx),b=(std::min)(size,y1+dy);
                        if (r<=l || b<=t) continue;
                        regions[count++]={l,t,r,b,dx,dy};
                        pixels+=unsigned((r-l)*(b-t));
                    }
            }
            void Scroll(SunProjection& p,int size,int dx,int dy)
            {
                int x=(int(p.wrap[0])+dx+size)%size,y=(int(p.wrap[1])+dy+size)%size;
                p.wrap[0]=unsigned(x);
                p.wrap[1]=unsigned(y);
                if (dx) Add(dx>0?size-dx:0,0,dx>0?size:-dx,size,size,x,y);
                if (dy) Add((std::max)(0,-dx),dy>0?size-dy:0,(std::min)(size,size-dx),dy>0?size:-dy,size,x,y);
            }
        };
        struct State
        {
            uint32_t key=0, last=0;
            bool valid=false;
        };
        SunProjection projection[Count]{};
        State state[Count]{};
        Update updates[2*Count]{};
        uint32_t epoch=0, mask=0, changedKeys=0, rebuilt=0, deferred=0;
        uint32_t late=0, rotated=0;
        // Lookups are counted before testing residency, including blend taps.
        // Dormant levels stay fully ray traced until demand returns.
        uint32_t dormant=0, demandMode=0;
        unsigned quiet[Count]{};
        void Observe(const uint32_t* lookups,uint32_t scene,uint32_t mode)
        {
            if (scene!=epoch || mode!=demandMode) return;
            for (unsigned i=2;i<Count;++i)
            {
                // The outermost level can cost a complete static bake for
                // just a few hundred distant receivers. Keep tracing those.
                const uint32_t minimum=i==4 ? 1024u : 64u;
                if (lookups[i]>=4u*minimum) { quiet[i]=0; dormant&=~(1u<<i); }
                else if (lookups[i]<minimum)
                {
                    if (quiet[i]<2) ++quiet[i];
                    if (quiet[i]==2) dormant|=1u<<i;
                }
                else quiet[i]=0;
            }
        }
        static float Dot(const float* a,const float* b)
        {
            return a[0]*b[0]+a[1]*b[1]+a[2]*b[2];
        }
        static void Cross(const float* a,const float* b,float* c)
        {
            c[0]=a[1]*b[2]-a[2]*b[1];
            c[1]=a[2]*b[0]-a[0]*b[2];
            c[2]=a[0]*b[1]-a[1]*b[0];
        }
        void Prepare(const float* eye,const float* sun,uint32_t scene,uint32_t frame,
            const uint32_t* keys,bool cut,uint32_t mode=0,bool adaptive=false)
        {
            const bool fresh=cut || epoch!=scene || mode!=demandMode;
            if (fresh || !adaptive)
            {
                dormant=0;
                std::fill_n(quiet,Count,0u);
            }
            demandMode=mode;
            mask=changedKeys=rebuilt=deferred=late=rotated=0;
            bool rebuiltFar=false;
            for (auto& u:updates) u={};
            constexpr unsigned period[]={1,1,2,4,8},phase[]={0,0,0,1,3};
            for (unsigned n=0;n<Count;++n)
            {
                // Rotate priority when several distant static sets change at once.
                const unsigned i=n<2?n:2+(n-2+frame%3)%3;
                auto& s=state[i];
                auto& p=projection[i];
                if (dormant&(1u<<i))
                {
                    s.valid=false;
                    p={};
                    continue;
                }
                const int size=int(Address(i).size);
                const float step=2.f*Extent(i)/float(size);
                const float angle=(std::min)(0.004f,(std::max)(0.0004f,step/60.f));
                float motion=0;
                for (unsigned k=0;k<3;++k) motion+=(p.axis[k]-sun[k])*(p.axis[k]-sun[k]);
                if (s.valid && s.key!=keys[i]) changedKeys|=1u<<i;
                const uint32_t age=frame-s.last;
                if (s.valid && age>period[i]) late|=1u<<i;
                if (s.valid && motion>angle*angle) rotated|=1u<<i;
                // A single missed update needs a fresh moving layer, but
                // the static projection and its caster key are still valid.
                bool reset=cut || scene!=epoch || !s.valid || s.key!=keys[i] || motion>angle*angle ||
                    std::abs(Dot(eye,p.axis)-p.axis[3])>256.f || age>period[i]+1u;
                const float x=Dot(eye,p.right)-p.right[3], y=Dot(eye,p.up)-p.up[3];
                if (!reset && age<=period[i] && frame%period[i]!=phase[i] &&
                    (std::max)(std::abs(x),std::abs(y))<Extent(i)*0.07f) continue;
                // Step the window in blocks, not one texel at a time.
                const int dx=reset?0:int(std::round(x/(step*32.f)))*32;
                const int dy=reset?0:-int(std::round(y/(step*32.f)))*32;
                reset|=std::abs(dx)>=size/2 || std::abs(dy)>=size/2;
                if (reset)
                {
                    // A zero projection sends all lookups to DXR. Never read a
                    // previous depth with a new transform or a missing caster.
                    if (adaptive && !fresh && i>=2 && rebuiltFar)
                    {
                        deferred|=1u<<i;
                        s.valid=false;
                        p={};
                        continue;
                    }
                    rebuilt|=1u<<i;
                    if (i>=2) rebuiltFar=true;
                    p={};
                    const float z[]={0,0,1},yAxis[]={0,1,0};
                    std::copy_n(sun,3,p.axis);
                    Cross(std::abs(sun[2])<0.98f?z:yAxis,p.axis,p.right);
                    const float inv=1.f/std::sqrt((std::max)(1.e-10f,Dot(p.right,p.right)));
                    for (int k=0;k<3;++k) p.right[k]*=inv;
                    Cross(p.axis,p.right,p.up);
                    p.right[3]=std::round(Dot(eye,p.right)/step)*step;
                    p.up[3]=std::round(Dot(eye,p.up)/step)*step;
                    p.axis[3]=Dot(eye,p.axis);
                    updates[i].Add(0,0,size,size,size,0,0);
                }
                else if (dx || dy)
                {
                    p.right[3]+=float(dx)*step;
                    p.up[3]-=float(dy)*step;
                    updates[i].Scroll(p,size,dx,dy);
                }
                if (updates[i].count) mask|=1u<<i;
                const int side=int(Address(i+Count).size);
                updates[i+Count].Add(0,0,side,side,side,0,0);
                mask|=1u<<(i+Count);
                s={keys[i],frame,true};
            }
            epoch=scene;
        }
    };
}
