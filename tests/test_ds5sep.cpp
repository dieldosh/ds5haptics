// SPDX-License-Identifier: MPL-2.0
// Pruebas de la IA propia (ds5sep.h): el cálculo cuadro a cuadro da lo mismo que el modelo
// completo (como en PyTorch), y el camino de sonido (48 -> 24 -> espectro -> 24 -> 48 kHz) deja
// pasar todo o nada según la máscara.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "ds5sep.h"

static int fails = 0;
#define CHECK(c, ...)                                \
    do {                                             \
        if (!(c)) {                                  \
            std::printf("FALLA: " __VA_ARGS__);      \
            std::printf("  (línea %d)\n", __LINE__); \
            ++fails;                                 \
        }                                            \
    } while (0)

static const int B = 257, C = 12, H = 20, S = 3;
static const int kDil[] = {1, 2, 4, 8};

struct T {
    std::string name;
    std::vector<uint32_t> shape;
    std::vector<float> v;
};

static std::vector<T> randomModel(float outBias) {
    std::mt19937 g(5);
    std::normal_distribution<float> n(0.0f, 1.0f);
    auto t = [&](const std::string& nm, std::vector<uint32_t> sh, float sd, float mean = 0.0f) {
        size_t tot = 1;
        for (auto s : sh) tot *= s;
        T x{nm, sh, std::vector<float>(tot)};
        for (auto& v : x.v) v = mean + sd * n(g);
        return x;
    };
    std::vector<T> m;
    m.push_back(t("inp.weight", {C, B, 1}, 0.1f));
    m.push_back(t("inp.bias", {C}, 0.1f));
    for (int i = 0; i < 4; ++i) {
        const std::string p = "blocks." + std::to_string(i) + ".";
        m.push_back(t(p + "norm.g", {C, 1}, 0.1f, 1.0f));
        m.push_back(t(p + "norm.b", {C, 1}, 0.1f));
        m.push_back(t(p + "up.weight", {H, C, 1}, 0.3f));
        m.push_back(t(p + "up.bias", {H}, 0.1f));
        m.push_back(t(p + "dw.weight", {H, 1, 3}, 0.5f));
        m.push_back(t(p + "dw.bias", {H}, 0.1f));
        m.push_back(t(p + "down.weight", {C, H, 1}, 0.3f));
        m.push_back(t(p + "down.bias", {C}, 0.1f));
    }
    m.push_back(t("norm.g", {C, 1}, 0.1f, 1.0f));
    m.push_back(t("norm.b", {C, 1}, 0.1f));
    m.push_back(t("out.weight", {S * B, C, 1}, outBias == 0.0f ? 0.3f : 0.0f));
    m.push_back(t("out.bias", {S * B}, outBias == 0.0f ? 0.1f : 0.0f, outBias));
    return m;
}

static void writeModel(const std::vector<T>& m, const char* path) {
    FILE* f = std::fopen(path, "wb");
    std::fwrite("DS5SEP1\0", 1, 8, f);
    const std::string cfg = "{\"c\": 12, \"h\": 20, \"dils\": [1, 2, 4, 8], \"stacks\": 1}";
    uint32_t n = uint32_t(cfg.size());
    std::fwrite(&n, 4, 1, f);
    std::fwrite(cfg.data(), 1, n, f);
    n = uint32_t(m.size());
    std::fwrite(&n, 4, 1, f);
    for (const auto& t : m) {
        n = uint32_t(t.name.size());
        std::fwrite(&n, 4, 1, f);
        std::fwrite(t.name.data(), 1, n, f);
        n = uint32_t(t.shape.size());
        std::fwrite(&n, 4, 1, f);
        std::fwrite(t.shape.data(), 4, t.shape.size(), f);
        std::fwrite(t.v.data(), 4, t.v.size(), f);
    }
    std::fclose(f);
}

// El modelo entero de una vez (como PyTorch: convoluciones con relleno a la izquierda)
static std::vector<float> fullModel(const std::vector<T>& m, const std::vector<float>& feat, int frames) {
    auto get = [&](const std::string& k) -> const std::vector<float>& {
        for (const auto& t : m) if (t.name == k) return t.v;
        static std::vector<float> none;
        return none;
    };
    auto gelu = [](float x) { return 0.5f * x * (1.0f + std::erf(x * 0.70710678f)); };
    auto norm = [&](const std::vector<float>& x, const std::vector<float>& g, const std::vector<float>& b, int t, std::vector<float>& y) {
        double mean = 0, var = 0;
        for (int c = 0; c < C; ++c) mean += x[size_t(c) * frames + t];
        mean /= C;
        for (int c = 0; c < C; ++c) var += (x[size_t(c) * frames + t] - mean) * (x[size_t(c) * frames + t] - mean);
        var /= C;
        for (int c = 0; c < C; ++c) y[size_t(c) * frames + t] = float((x[size_t(c) * frames + t] - mean) / std::sqrt(var + 1e-5)) * g[c] + b[c];
    };
    std::vector<float> x(size_t(C) * frames), y(x.size());
    const auto &iw = get("inp.weight"), &ib = get("inp.bias");
    for (int c = 0; c < C; ++c)
        for (int t = 0; t < frames; ++t) {
            float s = ib[c];
            for (int k = 0; k < B; ++k) s += iw[size_t(c) * B + k] * feat[size_t(t) * B + k];
            x[size_t(c) * frames + t] = s;
        }
    for (int bi = 0; bi < 4; ++bi) {
        const std::string p = "blocks." + std::to_string(bi) + ".";
        const int d = kDil[bi];
        for (int t = 0; t < frames; ++t) norm(x, get(p + "norm.g"), get(p + "norm.b"), t, y);
        std::vector<float> u(size_t(H) * frames), v(u.size());
        const auto &uw = get(p + "up.weight"), &ub = get(p + "up.bias");
        for (int j = 0; j < H; ++j)
            for (int t = 0; t < frames; ++t) {
                float s = ub[j];
                for (int c = 0; c < C; ++c) s += uw[size_t(j) * C + c] * y[size_t(c) * frames + t];
                u[size_t(j) * frames + t] = gelu(s);
            }
        const auto &dw = get(p + "dw.weight"), &db = get(p + "dw.bias");
        for (int j = 0; j < H; ++j)
            for (int t = 0; t < frames; ++t) {
                auto at = [&](int tt) { return tt < 0 ? 0.0f : u[size_t(j) * frames + tt]; };
                v[size_t(j) * frames + t] = gelu(db[j] + dw[j * 3] * at(t - 2 * d) + dw[j * 3 + 1] * at(t - d) + dw[j * 3 + 2] * at(t));
            }
        const auto &ow = get(p + "down.weight"), &ob = get(p + "down.bias");
        for (int c = 0; c < C; ++c)
            for (int t = 0; t < frames; ++t) {
                float s = ob[c];
                for (int j = 0; j < H; ++j) s += ow[size_t(c) * H + j] * v[size_t(j) * frames + t];
                x[size_t(c) * frames + t] += s;
            }
    }
    for (int t = 0; t < frames; ++t) norm(x, get("norm.g"), get("norm.b"), t, y);
    std::vector<float> out(size_t(frames) * S * B);
    const auto &w = get("out.weight"), &b = get("out.bias");
    for (int t = 0; t < frames; ++t)
        for (int o = 0; o < S * B; ++o) {
            float s = b[o];
            for (int c = 0; c < C; ++c) s += w[size_t(o) * C + c] * y[size_t(c) * frames + t];
            out[size_t(t) * S * B + o] = 1.0f / (1.0f + std::exp(-s));
        }
    return out;
}

int main() {
    const char* path = "test_ds5sep_model.bin";
    // Cuadro a cuadro == modelo entero
    {
        auto m = randomModel(0.0f);
        writeModel(m, path);
        ds5::Ds5SepModel model;
        CHECK(model.load(path), "carga del modelo (%s)", model.error().c_str());
        const int frames = 120;
        std::mt19937 g(9);
        std::uniform_real_distribution<float> u(0.0f, 2.0f);
        std::vector<float> feat(size_t(frames) * B);
        for (auto& f : feat) f = u(g);
        auto ref = fullModel(m, feat, frames);
        std::vector<float> out(size_t(S) * B);
        double mx = 0;
        for (int t = 0; t < frames; ++t) {
            model.step(&feat[size_t(t) * B], out.data());
            for (int k = 0; k < S * B; ++k) mx = std::max(mx, double(std::fabs(out[k] - ref[size_t(t) * S * B + k])));
        }
        CHECK(mx < 1e-4, "cuadro a cuadro igual que el modelo entero (dif. máx. %g)", mx);
    }
    // Archivo dañado / ausente
    {
        ds5::Ds5SepModel model;
        CHECK(!model.load("no_existe_ds5sep.bin") && !model.error().empty(), "sin archivo: avisa");
        FILE* f = std::fopen(path, "wb");
        std::fwrite("basura", 1, 6, f);
        std::fclose(f);
        CHECK(!model.load(path), "archivo dañado: no carga");
    }
    // Camino de sonido: máscara 1 -> pasa (con ~22 ms de demora); máscara 0 -> silencio
    for (float bias : {30.0f, -30.0f}) {
        writeModel(randomModel(bias), path);
        ds5::Ds5SepStream s;
        CHECK(s.model().load(path), "carga (%s)", s.model().error().c_str());
        s.setMix(1.0f, 1.0f);
        const size_t n = 48000;
        std::vector<float> x(n), y;
        // Ruido de banda limitada (graves y medios): la demora se puede medir sin ambigüedad
        std::mt19937 g(1);
        std::normal_distribution<float> nd(0.0f, 0.2f);
        float lp = 0;
        for (size_t i = 0; i < n; ++i) { lp += 0.15f * (nd(g) - lp); x[i] = lp; }
        std::vector<float> hap;
        s.process(x.data(), n, y, &hap);
        CHECK(y.size() == n && hap.size() == n, "sale lo mismo que entra (%zu, %zu)", y.size(), hap.size());
        double eh = 0, ex0 = 0;
        for (size_t i = 24000; i < 44000; ++i) eh += double(hap[i]) * hap[i], ex0 += double(x[i]) * x[i];
        if (bias > 0) CHECK(std::sqrt(eh / ex0) > 0.9, "vibración: con efectos 1 pasa (%.3f)", std::sqrt(eh / ex0));
        else CHECK(std::sqrt(eh / ex0) < 0.001, "vibración: con efectos 0 no pasa (%.5f)", std::sqrt(eh / ex0));
        // Mejor demora y ganancia
        size_t bestLag = 0;
        double best = -1, ey = 0, ex = 0;
        for (size_t lag = 0; lag < 2400; lag += 2) {
            double c = 0;
            for (size_t i = 24000; i < 44000; ++i) c += double(y[i]) * x[i - lag];
            if (c > best) best = c, bestLag = lag;
        }
        for (size_t i = 24000; i < 44000; ++i) ey += double(y[i]) * y[i], ex += double(x[i]) * x[i];
        const double gain = std::sqrt(ey / ex);
        if (bias > 0) {
            CHECK(gain > 0.9 && gain < 1.1, "máscara 1: pasa entero (ganancia %.3f)", gain);
            CHECK(bestLag > 900 && bestLag < 1300, "demora ~22 ms (%.1f ms)", bestLag / 48.0);
        } else {
            CHECK(gain < 0.001, "máscara 0: silencio (%.5f)", gain);
        }
    }
    // efectos_ia_desde: por el parlante solo los efectos agudos; la vibración sigue entera
    {
        writeModel(randomModel(30.0f), path);
        ds5::Ds5SepStream s;
        CHECK(s.model().load(path), "carga (%s)", s.model().error().c_str());
        s.setMix(0.0f, 1.0f);
        s.setEffectsFrom(6000);
        const size_t n = 48000;
        std::vector<float> x(n), y, hap;
        for (size_t i = 0; i < n; ++i) x[i] = 0.2f * std::sin(2.0f * 3.14159265f * 300.0f * float(i) / 48000.0f);   // grave: 300 Hz
        s.process(x.data(), n, y, &hap);
        double ey = 0, eh = 0, ex = 0;
        for (size_t i = 24000; i < 44000; ++i) ey += double(y[i]) * y[i], eh += double(hap[i]) * hap[i], ex += double(x[i]) * x[i];
        CHECK(std::sqrt(ey / ex) < 0.01, "efectos desde 6 kHz: los graves no salen por el parlante (%.3f)", std::sqrt(ey / ex));
        CHECK(std::sqrt(eh / ex) > 0.9, "efectos desde 6 kHz: la vibración sigue entera (%.3f)", std::sqrt(eh / ex));
        // Agudos sí pasan
        std::vector<float> xh(n), yh;
        ds5::Ds5SepStream s2;
        s2.model().load(path);
        s2.setMix(0.0f, 1.0f);
        s2.setEffectsFrom(6000);
        for (size_t i = 0; i < n; ++i) xh[i] = 0.2f * std::sin(2.0f * 3.14159265f * 9000.0f * float(i) / 48000.0f);
        s2.process(xh.data(), n, yh);
        double eyh = 0, exh = 0;
        for (size_t i = 24000; i < 44000; ++i) eyh += double(yh[i]) * yh[i], exh += double(xh[i]) * xh[i];
        CHECK(std::sqrt(eyh / exh) > 0.8, "efectos desde 6 kHz: un tono de 9 kHz pasa (%.3f)", std::sqrt(eyh / exh));
    }
    std::remove(path);
    if (fails) { std::printf("%d prueba(s) fallaron\n", fails); return 1; }
    std::printf("OK: IA propia (cuadro a cuadro, archivo y camino de sonido) correcta\n");
    return 0;
}
