#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ct::acq {
struct DetectorImageMap {
    int rawW = 0, rawH = 0, turns = 0;
    bool flipX = false, flipY = false;
    int x = 0, y = 0, w = 0, h = 0;
    bool operator==(const DetectorImageMap &) const = default;
    int fullW() const { return turns % 2 ? rawH : rawW; }
    int fullH() const { return turns % 2 ? rawW : rawH; }
    bool valid() const {
        return rawW > 0 && rawH > 0 && turns >= 0 && turns < 4 && w > 0 && h > 0 && x >= 0 && y >= 0 &&
               x <= fullW() - w && y <= fullH() - h;
    }
    bool identity() const { return !turns && !flipX && !flipY && w == rawW && h == rawH; }
    // Map an output pixel centre to its original detector column and row.
    std::array<int, 2> raw(int u, int v) const {
        u += x;
        v += y;
        if (flipX)
            u = fullW() - 1 - u;
        if (flipY)
            v = fullH() - 1 - v;
        switch (turns) {
        case 1:
            return {v, rawH - 1 - u};
        case 2:
            return {rawW - 1 - u, rawH - 1 - v};
        case 3:
            return {rawW - 1 - v, u};
        default:
            return {u, v};
        }
    }
    template <class T> std::vector<T> extract(const std::vector<T> &in, size_t stride = 0) const {
        if (!stride)
            stride = rawW;
        if (!valid() || stride < size_t(rawW) || in.size() / stride < size_t(rawH))
            return {};
        const auto a = raw(0, 0), b = raw(1, 0);
        const auto step = std::ptrdiff_t(b[1] - a[1]) * std::ptrdiff_t(stride) + b[0] - a[0];
        std::vector<T> out(size_t(w) * h);
        for (int j = 0; j < h; ++j) {
            auto p = raw(0, j);
            const auto *src = in.data() + size_t(p[1]) * stride + p[0];
            auto *dst = out.data() + size_t(j) * w;
            for (int i = 0; i < w; ++i)
                dst[i] = src[step * i];
        }
        return out;
    }
};
struct DetectorImageProfile {
    int turns = 0;
    bool flipX = false, flipY = false;
    using Size = std::pair<int, int>;
    std::map<Size, std::array<int, 4>> regions;
    DetectorImageMap resolve(int w, int h) const;
    bool load(const std::wstring &folder, const std::string &key);
    bool save(const std::wstring &folder, const std::string &key) const;
};
struct DetectorImageSource {
    std::string key;
    DetectorImageProfile profile;
    bool loaded = true;
    int width = 0, height = 0;
    std::shared_ptr<const std::vector<std::uint16_t>> pixels;
};
} // namespace ct::acq
