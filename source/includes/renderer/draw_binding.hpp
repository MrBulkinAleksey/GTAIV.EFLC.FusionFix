#pragma once

namespace RenderScene
{
    // Keep this local to a sequence of draws that owns the binding.
    // A failed setter leaves the device state unknown, even for the old key.
    template<class T>
    class DrawBinding
    {
        T value{};
        bool valid = false;

    public:
        template<class Apply>
        bool Set(const T& next, Apply apply)
        {
            if (valid && value == next) return true;
            valid = apply(next);
            if (valid) value = next;
            return valid;
        }
    };
}
