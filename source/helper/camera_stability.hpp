#pragma once
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace RenderScene
{
    // One fixed location per 4x4 block. Vary both low coordinate bits
    // across blocks so every checker phase contributes to the estimate.
    class CameraStability
    {
    public:
        static constexpr std::array<unsigned,4> Lags{1,4,8,64};
        struct Result
        {
            unsigned samples = 0;
            double mean = 0;
            std::array<double,Lags.size()> rms{};
        };

        template<class Luminance>
        Result Observe(unsigned width, unsigned height, Luminance read)
        {
            if (width!=w || height!=h)
            {
                w=width;
                h=height;
                count=0;
            }
            Result result{};
            if (!w || !h) return result;
            auto& current=history[count%history.size()];
            current.resize(std::size_t((w+3)/4)*((h+3)/4));
            for (unsigned y=0;y<h;y+=4)
                for (unsigned x=0;x<w;x+=4)
                {
                    uint32_t bits=(result.samples+1u)*0x9e3779b9u;
                    bits^=bits>>16u;
                    const float value=read(x+(bits&3u)%(w-x),y+((bits>>2u)&3u)%(h-y));
                    result.mean+=value;
                    current[result.samples++]=std::log2(1.f+value);
                }
            result.mean/=result.samples;
            for (std::size_t j=0;j<Lags.size() && count>=Lags[j];++j)
            {
                const auto& previous=history[(count-Lags[j])%history.size()];
                double sum=0;
                for (std::size_t i=0;i<current.size();++i)
                {
                    const double delta=current[i]-previous[i];
                    sum+=delta*delta;
                }
                result.rms[j]=std::sqrt(sum/result.samples);
            }
            ++count;
            return result;
        }

    private:
        unsigned w=0, h=0, count=0;
        // The extra slot keeps the oldest lag intact until comparison.
        std::array<std::vector<float>,Lags.back()+1> history;
    };
}
