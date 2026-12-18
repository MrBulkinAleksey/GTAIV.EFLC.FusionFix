// Offline lookup asset generation. Run from the repository root with
// node tools/make_camera_noise.mjs. No generator is needed at build time.
import { writeFileSync } from 'node:fs'

function cameraNoise() {
    // One RG8 pair per pixel. Each slice visits every 32x32 stratum
    // exactly once and has four copies of each rank in each component.
    const side = 32, slice = side * side, frames = 64
    const values = new Uint16Array(slice * frames)
    let seed = 0x9f314a67
    function random() {
        seed ^= seed << 13
        seed ^= seed >>> 17
        seed ^= seed << 5
        return (seed >>> 0) / 4294967296
    }
    function shuffle(v) {
        for (let i = v.length - 1; i > 0; --i) {
            const j = Math.floor(random() * (i + 1))
            const old = v[i]
            v[i] = v[j]
            v[j] = old
        }
    }
    const ranks = Uint8Array.from({ length: side }, (_, i) => i & 7)
    for (let f = 0; f < frames; ++f) {
        const plane = values.subarray(f * slice, (f + 1) * slice)
        for (let x = 0; x < side; ++x) {
            shuffle(ranks)
            for (let y = 0; y < side; ++y) plane[y * side + x] = 8 * x + ranks[y]
        }
        for (let y = 0; y < side; ++y) {
            shuffle(ranks)
            for (let x = 0; x < side; ++x) plane[y * side + x] |= (8 * y + ranks[x]) << 8
        }
        shuffle(plane)
    }

    // Penalize nearby vectors on the torus. Also separate each component
    // so the radius and angle are useful when consumed independently.
    const kernel = new Float64Array(65536)
    const falloff = d => Math.exp(-(Math.min(d, 256 - d) ** 2) / (2 * 32 * 32))
    for (let i = 0; i < kernel.length; ++i) {
        const x = falloff(i & 255), y = falloff(i >> 8)
        kernel[i] = x * y + 0.25 * (x + y)
    }
    const offsets = [], weights = []
    function add(dx, dy, dt, weight) {
        offsets.push([dx, dy, dt])
        weights.push(weight)
    }
    for (let y = -3; y <= 3; ++y)
        for (let x = -3; x <= 3; ++x) {
            const r = x * x + y * y
            if (r > 0 && r <= 10) add(x, y, 0, Math.exp(-r / 3.2))
        }
    // Temporal neighbours at fixed XY, including rotating camera strides.
    for (const sign of [-1, 1])
        for (const t of [1, 2, 3, 4, 8])
            add(0, 0, sign * t, 1.4 * Math.exp(-t * t / 9) + (t === 8 ? 0.18 : 0))
    const n = offsets.length
    const neighbours = new Uint16Array(values.length * n)
    for (let i = 0; i < values.length; ++i)
        for (let k = 0; k < n; ++k) {
            const [x, y, t] = offsets[k]
            neighbours[i * n + k] = ((i + x) & 31) | ((((i >> 5) + y) & 31) << 5) |
                ((((i >> 10) + t) & 63) << 10)
        }
    function cost(a, b) {
        return kernel[((a - b) & 255) | (((a & 0xff00) - (b & 0xff00)) & 0xff00)]
    }
    function change(i, j) {
        const a = values[i], b = values[j]
        let delta = 0
        for (let k = 0; k < n; ++k) {
            const other = neighbours[i * n + k]
            if (other === j) continue
            const v = values[other]
            delta += weights[k] * (cost(b, v) - cost(a, v))
        }
        return delta
    }
    // Swapping within a slice preserves all spatial strata. Exclude the
    // pair's mutual interaction since it is invariant under the swap.
    for (let pass = 0; pass < 48; ++pass) {
        const temperature = 0.25 * (1 - pass / 48) ** 3
        for (let k = 0; k < values.length; ++k) {
            const i = Math.floor(random() * values.length)
            const j = (i & ~1023) + Math.floor(random() * slice)
            if (i === j) continue
            const delta = change(i, j) + change(j, i)
            if (delta <= 0 || random() < Math.exp(-delta / temperature)) {
                const v = values[i]
                values[i] = values[j]
                values[j] = v
            }
        }
    }
    const bytes = new Uint8Array(2 * values.length)
    values.forEach((v, i) => { bytes[2 * i] = v & 255; bytes[2 * i + 1] = v >> 8 })
    return bytes
}

writeFileSync('source/helper/camera_stbn.rg8', cameraNoise())
