// SPDX-License-Identifier: MPL-2.0
// This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
// If a copy of the MPL was not distributed with this file, You can obtain one at
// https://mozilla.org/MPL/2.0/.
//
// ds5sep.h — EXPERIMENTAL: la IA propia de ds5haptics que separa el sonido del juego en voz,
// música y efectos, cuadro a cuadro y mirando solo hacia atrás (portable, sin librerías).
//
// El modelo se entrena aparte (carpeta ia/, entrenar.py) y se guarda en ds5sep.bin. Es el mismo
// cálculo que modelo.py (Ds5Sep), hecho de a un cuadro por vez:
//   48 kHz -> 24 kHz -> espectro (ventana 512, salto 128 = 5,3 ms) -> |X|^0.3 ->
//   entrada (1x1) -> bloques [norma, 1x1 + GELU, conv por canal dilatada (causal) + GELU, 1x1,
//   suma] -> norma -> salida (1x1) -> sigmoide = máscara por fuente y frecuencia ->
//   (voz x vol_voz + efectos x vol_efectos) x X -> espectro inverso -> 24 kHz -> 48 kHz.
// Demora total: ~22 ms (la ventana del espectro + los filtros de cambio de frecuencia).
#pragma once
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace ds5 {

class Ds5SepModel {
public:
    static constexpr int kBins = 257, kSources = 3;

    // Carga ds5sep.bin. false (y error()) si falta o no es válido.
    bool load(const std::string& path) {
        err_.clear();
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) { err_ = "no está " + path; return false; }
        std::vector<char> d;
        char buf[1 << 16];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) d.insert(d.end(), buf, buf + n);
        std::fclose(f);
        size_t p = 0;
        auto u32 = [&](uint32_t& v) { if (p + 4 > d.size()) return false; std::memcpy(&v, &d[p], 4); p += 4; return true; };
        if (d.size() < 8 || (std::memcmp(d.data(), "DS5SEP1\0", 8) != 0 && std::memcmp(d.data(), "DS5SEP2\0", 8) != 0)) {
            err_ = "archivo de modelo no válido";
            return false;
        }
        bands_ = d[6] == '2';   // v2: modelo por bandas
        p = 8;
        uint32_t len, count;
        if (!u32(len) || p + len > d.size()) { err_ = "configuración dañada"; return false; }
        cfg_.assign(&d[p], len);
        p += len;
        if (!u32(count)) { err_ = "archivo dañado"; return false; }
        std::map<std::string, std::vector<float>> t;
        std::map<std::string, std::vector<uint32_t>> shapes;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t nl, nd;
            if (!u32(nl) || p + nl > d.size()) { err_ = "archivo dañado"; return false; }
            std::string name(&d[p], nl);
            p += nl;
            if (!u32(nd) || nd > 4) { err_ = "archivo dañado"; return false; }
            std::vector<uint32_t> sh(nd);
            size_t total = 1;
            for (auto& s : sh) { if (!u32(s)) { err_ = "archivo dañado"; return false; } total *= s; }
            if (p + total * 4 > d.size()) { err_ = "archivo dañado"; return false; }
            std::vector<float> v(total);
            std::memcpy(v.data(), &d[p], total * 4);
            p += total * 4;
            t[name] = std::move(v);
            shapes[name] = sh;
        }
        auto get = [&](const std::string& k, size_t expect, std::vector<float>& out) {
            auto it = t.find(k);
            if (it == t.end() || it->second.size() != expect) { err_ = "falta o no coincide: " + k; return false; }
            out = it->second;
            return true;
        };
        // Tamaños a partir de los pesos
        if (bands_) {
            widths_ = intList("widths");
            int sum = 0;
            for (int w : widths_) sum += w;
            if (widths_.empty() || sum != kBins) { err_ = "bandas no válidas"; return false; }
            auto it0 = shapes.find("inp.0.weight");
            if (it0 == shapes.end() || it0->second.size() != 2) { err_ = "falta inp.0.weight"; return false; }
            c_ = int(it0->second[0]);
            auto me = intList("mix_every");
            mixEvery_ = me.empty() ? 2 : std::max(1, me[0]);
        } else {
            auto it = shapes.find("inp.weight");
            if (it == shapes.end() || it->second.size() < 2 || it->second[1] != kBins) { err_ = "falta inp.weight"; return false; }
            c_ = int(it->second[0]);
        }
        blocks_.clear();
        for (int b = 0;; ++b) {
            const std::string pre = "blocks." + std::to_string(b) + ".";
            auto up = shapes.find(pre + "up.weight");
            if (up == shapes.end()) break;
            Block bl;
            bl.h = int(up->second[0]);
            if (!get(pre + "norm.g", size_t(c_), bl.ng) || !get(pre + "norm.b", size_t(c_), bl.nb) ||
                !get(pre + "up.weight", size_t(bl.h) * c_, bl.upW) || !get(pre + "up.bias", size_t(bl.h), bl.upB) ||
                !get(pre + "dw.weight", size_t(bl.h) * 3, bl.dwW) || !get(pre + "dw.bias", size_t(bl.h), bl.dwB) ||
                !get(pre + "down.weight", size_t(c_) * bl.h, bl.downW) || !get(pre + "down.bias", size_t(c_), bl.downB))
                return false;
            blocks_.push_back(std::move(bl));
        }
        if (blocks_.empty()) { err_ = "el modelo no tiene bloques"; return false; }
        // Dilataciones: de la configuración ("dils": [1, 2, ...]); si no, 1, 2, 4, ...
        std::vector<int> dils = intList("dils");
        const size_t nb = bands_ ? widths_.size() : 1;   // por bandas: una historia por banda
        for (size_t b = 0; b < blocks_.size(); ++b) {
            int dil = dils.empty() ? (1 << (b % 8)) : dils[b % dils.size()];
            if (dil < 1) dil = 1;
            blocks_[b].dil = dil;
            blocks_[b].hist.assign(size_t(2 * dil + 1) * blocks_[b].h * nb, 0.0f);
            blocks_[b].pos = 0;
        }
        if (bands_) return loadBands(get);
        if (!get("inp.weight", size_t(c_) * kBins, inW_) || !get("inp.bias", size_t(c_), inB_) ||
            !get("norm.g", size_t(c_), ng_) || !get("norm.b", size_t(c_), nb_) ||
            !get("out.weight", size_t(kSources) * kBins * c_, outW_) || !get("out.bias", size_t(kSources) * kBins, outB_))
            return false;
        x_.assign(size_t(c_), 0.0f);
        y_.assign(size_t(c_), 0.0f);
        size_t hmax = 0;
        for (auto& bl : blocks_) hmax = std::max(hmax, size_t(bl.h));
        u_.assign(hmax, 0.0f);
        v_.assign(hmax, 0.0f);
        loaded_ = true;
        return true;
    }

    bool loaded() const { return loaded_; }
    bool bands() const { return bands_; }
    const std::string& error() const { return err_; }
    size_t params() const {
        size_t n = inW_.size() + inB_.size() + ng_.size() + nb_.size() + outW_.size() + outB_.size();
        for (auto& bd : bandW_) n += bd.inW.size() + bd.inB.size() + bd.outW.size() + bd.outB.size();
        for (auto& m : mixers_) n += m.ng.size() * 2 + m.convW.size() + m.convB.size() + m.pwW.size() + m.pwB.size();
        for (auto& b : blocks_) n += b.ng.size() * 2 + b.upW.size() + b.upB.size() + b.dwW.size() + b.dwB.size() + b.downW.size() + b.downB.size();
        return n;
    }

    void reset() {
        for (auto& b : blocks_) { std::fill(b.hist.begin(), b.hist.end(), 0.0f); b.pos = 0; }
    }

    // Un cuadro: feat = |X|^0.3 (257) -> masks = 3 x 257 (voz, música, efectos)
    void step(const float* feat, float* masks) {
        if (bands_) { stepBands(feat, masks); return; }
        // Entrada
        for (int c = 0; c < c_; ++c) {
            const float* w = &inW_[size_t(c) * kBins];
            float s = inB_[c];
            for (int k = 0; k < kBins; ++k) s += w[k] * feat[k];
            x_[c] = s;
        }
        for (auto& bl : blocks_) {
            norm(x_.data(), bl.ng.data(), bl.nb.data(), y_.data());
            const int h = bl.h;
            // 1x1 + GELU -> historia (anillo de 2*dil+1 cuadros)
            float* cur = &bl.hist[size_t(bl.pos) * h];
            for (int j = 0; j < h; ++j) {
                const float* w = &bl.upW[size_t(j) * c_];
                float s = bl.upB[j];
                for (int c = 0; c < c_; ++c) s += w[c] * y_[c];
                cur[j] = gelu(s);
            }
            const int len = 2 * bl.dil + 1;
            const float* m1 = &bl.hist[size_t((bl.pos - bl.dil + len) % len) * h];
            const float* m2 = &bl.hist[size_t((bl.pos - 2 * bl.dil + 2 * len) % len) * h];
            bl.pos = (bl.pos + 1) % len;
            // conv por canal: w0*u[t-2d] + w1*u[t-d] + w2*u[t]
            for (int j = 0; j < h; ++j) {
                const float* w = &bl.dwW[size_t(j) * 3];
                v_[j] = gelu(bl.dwB[j] + w[0] * m2[j] + w[1] * m1[j] + w[2] * cur[j]);
            }
            for (int c = 0; c < c_; ++c) {
                const float* w = &bl.downW[size_t(c) * h];
                float s = bl.downB[c];
                for (int j = 0; j < h; ++j) s += w[j] * v_[j];
                x_[c] += s;
            }
        }
        norm(x_.data(), ng_.data(), nb_.data(), y_.data());
        for (int o = 0; o < kSources * kBins; ++o) {
            const float* w = &outW_[size_t(o) * c_];
            float s = outB_[o];
            for (int c = 0; c < c_; ++c) s += w[c] * y_[c];
            masks[o] = 1.0f / (1.0f + std::exp(-s));
        }
    }

private:
    template <class Get>
    bool loadBands(Get& get) {
        const int K = int(widths_.size());
        bandW_.assign(size_t(K), {});
        for (int k = 0; k < K; ++k) {
            const std::string i = std::to_string(k);
            auto& bd = bandW_[size_t(k)];
            const size_t w = size_t(widths_[size_t(k)]);
            if (!get("inp." + i + ".weight", size_t(c_) * w, bd.inW) || !get("inp." + i + ".bias", size_t(c_), bd.inB) ||
                !get("out." + i + ".weight", size_t(kSources) * w * c_, bd.outW) || !get("out." + i + ".bias", size_t(kSources) * w, bd.outB))
                return false;
        }
        mixers_.clear();
        for (size_t j = 0; j * mixEvery_ + mixEvery_ - 1 < blocks_.size(); ++j) {
            const std::string pre = "mixers." + std::to_string(j) + ".";
            Mixer m;
            if (!get(pre + "norm.g", size_t(c_), m.ng) || !get(pre + "norm.b", size_t(c_), m.nb) ||
                !get(pre + "conv.weight", size_t(c_) * c_ * 3, m.convW) || !get(pre + "conv.bias", size_t(c_), m.convB) ||
                !get(pre + "pw.weight", size_t(c_) * c_, m.pwW) || !get(pre + "pw.bias", size_t(c_), m.pwB))
                return false;
            mixers_.push_back(std::move(m));
        }
        if (!get("norm.g", size_t(c_), ng_) || !get("norm.b", size_t(c_), nb_)) return false;
        bx_.assign(size_t(K) * c_, 0.0f);
        by_.assign(size_t(K) * c_, 0.0f);
        bz_.assign(size_t(c_), 0.0f);
        y_.assign(size_t(c_), 0.0f);
        size_t hmax = 0, wmax = 0;
        for (auto& bl : blocks_) hmax = std::max(hmax, size_t(bl.h));
        for (int w : widths_) wmax = std::max(wmax, size_t(w));
        u_.assign(hmax, 0.0f);
        v_.assign(hmax, 0.0f);
        o_.assign(size_t(kSources) * wmax, 0.0f);
        loaded_ = true;
        return true;
    }

    std::vector<int> intList(const char* key) const {
        std::vector<int> r;
        const size_t k = cfg_.find(std::string("\"") + key + "\"");
        if (k == std::string::npos) return r;
        size_t c = cfg_.find(':', k);
        if (c == std::string::npos) return r;
        ++c;
        while (c < cfg_.size() && cfg_[c] == ' ') ++c;
        if (c < cfg_.size() && cfg_[c] != '[') { r.push_back(std::atoi(cfg_.c_str() + c)); return r; }
        const size_t e = cfg_.find(']', c);
        if (e == std::string::npos) return r;
        const std::string s = cfg_.substr(c + 1, e - c - 1);
        size_t pos = 0;
        while (pos < s.size()) {
            size_t q = s.find(',', pos);
            r.push_back(std::atoi(s.substr(pos, q == std::string::npos ? std::string::npos : q - pos).c_str()));
            if (q == std::string::npos) break;
            pos = q + 1;
        }
        return r;
    }

    // Modelo por bandas, un cuadro
    void stepBands(const float* feat, float* masks) {
        const int K = int(widths_.size()), C = c_;
        // Entrada por banda
        for (int k = 0, e = 0; k < K; e += widths_[size_t(k)], ++k) {
            const auto& bd = bandW_[size_t(k)];
            const int w = widths_[size_t(k)];
            float* x = &bx_[size_t(k) * C];
            for (int c = 0; c < C; ++c) {
                float s = bd.inB[c];
                const float* wr = &bd.inW[size_t(c) * w];
                for (int j = 0; j < w; ++j) s += wr[j] * feat[e + j];
                x[c] = s;
            }
        }
        size_t mi = 0;
        for (size_t bi = 0; bi < blocks_.size(); ++bi) {
            auto& bl = blocks_[bi];
            const int h = bl.h, len = 2 * bl.dil + 1;
            const size_t pos = size_t(bl.pos), p1 = size_t((bl.pos - bl.dil + len) % len), p2 = size_t((bl.pos - 2 * bl.dil + 2 * len) % len);
            for (int k = 0; k < K; ++k) {
                float* x = &bx_[size_t(k) * C];
                float* hist = &bl.hist[size_t(k) * len * h];
                norm(x, bl.ng.data(), bl.nb.data(), y_.data());
                float* cur = &hist[pos * h];
                for (int j = 0; j < h; ++j) {
                    const float* w = &bl.upW[size_t(j) * C];
                    float s = bl.upB[j];
                    for (int c = 0; c < C; ++c) s += w[c] * y_[c];
                    cur[j] = gelu(s);
                }
                const float* m1 = &hist[p1 * h];
                const float* m2 = &hist[p2 * h];
                for (int j = 0; j < h; ++j) {
                    const float* w = &bl.dwW[size_t(j) * 3];
                    v_[j] = gelu(bl.dwB[j] + w[0] * m2[j] + w[1] * m1[j] + w[2] * cur[j]);
                }
                for (int c = 0; c < C; ++c) {
                    const float* w = &bl.downW[size_t(c) * h];
                    float s = bl.downB[c];
                    for (int j = 0; j < h; ++j) s += w[j] * v_[j];
                    x[c] += s;
                }
            }
            bl.pos = (bl.pos + 1) % len;
            if (int(bi) % mixEvery_ == mixEvery_ - 1 && mi < mixers_.size()) {
                const auto& m = mixers_[mi++];
                for (int k = 0; k < K; ++k) norm(&bx_[size_t(k) * C], m.ng.data(), m.nb.data(), &by_[size_t(k) * C]);
                for (int k = 0; k < K; ++k) {
                    // conv por bandas (k-1, k, k+1; afuera = 0) -> GELU -> 1x1 -> suma
                    for (int co = 0; co < C; ++co) {
                        float s = m.convB[co];
                        for (int t = 0; t < 3; ++t) {
                            const int kk = k - 1 + t;
                            if (kk < 0 || kk >= K) continue;
                            const float* yin = &by_[size_t(kk) * C];
                            const float* w = &m.convW[size_t(co) * C * 3];
                            for (int ci = 0; ci < C; ++ci) s += w[size_t(ci) * 3 + t] * yin[ci];
                        }
                        bz_[co] = gelu(s);
                    }
                    float* x = &bx_[size_t(k) * C];
                    for (int co = 0; co < C; ++co) {
                        const float* w = &m.pwW[size_t(co) * C];
                        float s = m.pwB[co];
                        for (int ci = 0; ci < C; ++ci) s += w[ci] * bz_[ci];
                        x[co] += s;
                    }
                }
            }
        }
        // Salida por banda
        for (int k = 0, e = 0; k < K; e += widths_[size_t(k)], ++k) {
            const auto& bd = bandW_[size_t(k)];
            const int w = widths_[size_t(k)];
            norm(&bx_[size_t(k) * C], ng_.data(), nb_.data(), y_.data());
            for (int o = 0; o < kSources * w; ++o) {
                const float* wr = &bd.outW[size_t(o) * C];
                float s = bd.outB[o];
                for (int c = 0; c < C; ++c) s += wr[c] * y_[c];
                const int src = o / w, j = o % w;
                masks[src * kBins + e + j] = 1.0f / (1.0f + std::exp(-s));
            }
        }
    }

    struct BandW {
        std::vector<float> inW, inB, outW, outB;
    };
    struct Mixer {
        std::vector<float> ng, nb, convW, convB, pwW, pwB;
    };
    bool bands_ = false;
    int mixEvery_ = 2;
    std::vector<int> widths_;
    std::vector<BandW> bandW_;
    std::vector<Mixer> mixers_;
    std::vector<float> bx_, by_, bz_, o_;

    struct Block {
        int h = 0, dil = 1, pos = 0;
        std::vector<float> ng, nb, upW, upB, dwW, dwB, downW, downB, hist;
    };

    static float gelu(float x) { return 0.5f * x * (1.0f + std::erf(x * 0.70710678f)); }

    void norm(const float* x, const float* g, const float* b, float* y) const {
        double m = 0;
        for (int c = 0; c < c_; ++c) m += x[c];
        m /= c_;
        double v = 0;
        for (int c = 0; c < c_; ++c) v += (x[c] - m) * (x[c] - m);
        v /= c_;
        const float inv = float(1.0 / std::sqrt(v + 1e-5));
        for (int c = 0; c < c_; ++c) y[c] = (x[c] - float(m)) * inv * g[c] + b[c];
    }

    bool loaded_ = false;
    std::string err_, cfg_;
    int c_ = 0;
    std::vector<float> inW_, inB_, ng_, nb_, outW_, outB_, x_, y_, u_, v_;
    std::vector<Block> blocks_;
};

// Todo el camino: 48 kHz mono -> voz y efectos sin música (48 kHz mono)
class Ds5SepStream {
public:
    static constexpr int kN = 512, kHop = 128, kBins = 257;

    Ds5SepStream() {
        win_.resize(kN);
        for (int i = 0; i < kN; ++i) win_[i] = float(std::sqrt(0.5 - 0.5 * std::cos(2.0 * 3.14159265358979 * i / kN)));
        tw_.resize(kN / 2);
        for (int k = 0; k < kN / 2; ++k) tw_[k] = std::polar(1.0f, float(-2.0 * 3.14159265358979 * k / kN));
        in_.assign(kN, 0.0f);
        ola_.assign(kN, 0.0f);
        olaH_.assign(kN, 0.0f);
        spec_.resize(kN);
        feat_.resize(kBins);
        masks_.resize(size_t(3) * kBins);
        // Filtro de media banda (63 coeficientes, corte 10,5 kHz a 48 kHz) para 48 <-> 24 kHz
        const int taps = 63;
        fir_.resize(taps);
        double sum = 0;
        for (int i = 0; i < taps; ++i) {
            const double t = i - (taps - 1) / 2.0;
            const double fc = 10500.0 / 48000.0;
            const double sinc = t == 0 ? 2 * fc : std::sin(2 * 3.14159265358979 * fc * t) / (3.14159265358979 * t);
            const double w = 0.42 - 0.5 * std::cos(2 * 3.14159265358979 * i / (taps - 1)) + 0.08 * std::cos(4 * 3.14159265358979 * i / (taps - 1));
            fir_[i] = float(sinc * w);
            sum += fir_[i];
        }
        for (auto& c : fir_) c = float(c / sum);
        dHist_.assign(taps, 0.0f);
        uHist_.assign(taps, 0.0f);
        uHistH_.assign(taps, 0.0f);
    }

    Ds5SepModel& model() { return model_; }

    // Volumen de la voz y de los efectos (0..2); la música nunca pasa
    void setMix(float voice, float effects) { wv_ = voice, we_ = effects; }

    // Efectos por el parlante solo desde 'hz' hacia arriba (0 = todos): los graves quedan para la
    // vibración. Corte suave de una octava (de hz/2 a hz). No toca la vibración ni las voces.
    void setEffectsFrom(int hz) {
        if (hz == effFromHz_) return;
        effFromHz_ = hz;
        effW_.assign(kBins, 1.0f);
        if (hz <= 0) return;
        const float hi = float(hz), lo = 0.5f * hi;
        for (int k = 0; k < kBins; ++k) {
            const float f = float(k) * 24000.0f / float(kN);
            if (f <= lo) effW_[k] = 0.0f;
            else if (f < hi) { const float t = std::sin(1.5707963f * (f - lo) / (hi - lo)); effW_[k] = t * t; }
        }
    }

    // Mono 48 kHz -> agrega n muestras a 'out' (lo mismo, ~22 ms después, sin la música).
    // Si se pasa 'hap', agrega ahí solo los efectos (sin voz ni música): para la vibración.
    void process(const float* x, size_t n, std::vector<float>& out, std::vector<float>* hap = nullptr) {
        hapOn_ = hap != nullptr;
        for (size_t i = 0; i < n; ++i) {
            // 48 -> 24 kHz: filtrar y quedarse con una de cada dos
            dHist_[dPos_] = x[i];
            dPos_ = (dPos_ + 1) % dHist_.size();
            if (++phase_ & 1) {
                out.push_back(upsample(uHist_, uPos_, 0.0f, false));
                if (hap) hap->push_back(upsample(uHistH_, uPosH_, 0.0f, false));
                continue;
            }
            float s = 0;
            for (size_t k = 0; k < fir_.size(); ++k) s += fir_[k] * dHist_[(dPos_ + k) % dHist_.size()];
            float yh = 0;
            const float y24 = push24(s, yh);
            out.push_back(upsample(uHist_, uPos_, y24, true));
            if (hap) hap->push_back(upsample(uHistH_, uPosH_, yh, true));
        }
    }

private:
    // Una muestra a 24 kHz entra; sale la muestra procesada que toca
    float push24(float s, float& yh) {
        in_[fill_++] = s;
        const float y = ola_[outPos_];
        yh = olaH_[outPos_];
        ola_[outPos_] = 0.0f;
        olaH_[outPos_] = 0.0f;
        if (++outPos_ == kHop) {
            std::copy(ola_.begin() + kHop, ola_.end(), ola_.begin());
            std::fill(ola_.end() - kHop, ola_.end(), 0.0f);
            std::copy(olaH_.begin() + kHop, olaH_.end(), olaH_.begin());
            std::fill(olaH_.end() - kHop, olaH_.end(), 0.0f);
            outPos_ = 0;
        }
        if (fill_ == kN) {
            frame();
            std::copy(in_.begin() + kHop, in_.end(), in_.begin());
            fill_ = kN - kHop;
        }
        return y;
    }

    // 24 -> 48 kHz: intercalar ceros y filtrar (x2 para no perder volumen)
    float upsample(std::vector<float>& h, size_t& pos, float v, bool real) {
        h[pos] = real ? 2.0f * v : 0.0f;
        pos = (pos + 1) % h.size();
        float s = 0;
        for (size_t k = 0; k < fir_.size(); ++k) s += fir_[k] * h[(pos + k) % h.size()];
        return s;
    }

    void frame() {
        for (int i = 0; i < kN; ++i) spec_[i] = std::complex<float>(in_[i] * win_[i], 0.0f);
        fft(spec_, false);
        for (int k = 0; k < kBins; ++k) feat_[k] = std::pow(std::abs(spec_[k]) + 1e-12f, 0.3f);
        if (model_.loaded()) model_.step(feat_.data(), masks_.data());
        if (hapOn_) specH_ = spec_;
        for (int k = 0; k < kBins; ++k) {
            const float m = model_.loaded() ? std::min(1.0f, wv_ * masks_[k] + we_ * effW_[k] * masks_[2 * kBins + k]) : 0.0f;
            spec_[k] *= m;
            if (k > 0 && k < kN / 2) spec_[kN - k] = std::conj(spec_[k]);
            if (hapOn_) {   // vibración: solo los efectos
                specH_[k] *= model_.loaded() ? masks_[2 * kBins + k] : 0.0f;
                if (k > 0 && k < kN / 2) specH_[kN - k] = std::conj(specH_[k]);
            }
        }
        fft(spec_, true);
        const float sc = 0.5f / float(kN);
        for (int i = 0; i < kN; ++i) ola_[i] += spec_[i].real() * win_[i] * sc;
        if (hapOn_) {
            fft(specH_, true);
            for (int i = 0; i < kN; ++i) olaH_[i] += specH_[i].real() * win_[i] * sc;
        }
    }

    void fft(std::vector<std::complex<float>>& a, bool inverse) {
        const size_t n = a.size();
        for (size_t i = 1, j = 0; i < n; ++i) {
            size_t bit = n >> 1;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) std::swap(a[i], a[j]);
        }
        for (size_t len = 2; len <= n; len <<= 1) {
            const size_t step = n / len;
            for (size_t i = 0; i < n; i += len)
                for (size_t j = 0; j < len / 2; ++j) {
                    std::complex<float> w = tw_[j * step];
                    if (inverse) w = std::conj(w);
                    const std::complex<float> u = a[i + j], v = a[i + j + len / 2] * w;
                    a[i + j] = u + v;
                    a[i + j + len / 2] = u - v;
                }
        }
    }

    Ds5SepModel model_;
    std::vector<float> win_, in_, ola_, olaH_, feat_, masks_, fir_, dHist_, uHist_, uHistH_;
    std::vector<float> effW_ = std::vector<float>(kBins, 1.0f);
    int effFromHz_ = 0;
    std::vector<std::complex<float>> spec_, specH_, tw_;
    size_t fill_ = kN - kHop, outPos_ = 0, dPos_ = 0, uPos_ = 0, uPosH_ = 0;
    bool hapOn_ = false;
    unsigned phase_ = 0;
    float wv_ = 0.0f, we_ = 1.0f;
};

// Volumen de lo que separa la IA: relativo al volumen general del juego (así un juego bajito
// igual se escucha), sin saturar
class SepLeveler {
public:
    void setGain(float g) { gain_ = g; }
    float run(float full, float x) {
        e_ += (full * full - e_) * 0.0007f;              // ~30 ms
        const float l = std::sqrt(e_);
        ref_ = l > ref_ ? ref_ + (l - ref_) * 0.00007f : std::max(ref_ * 0.999993f, 0.02f);   // sube en ~0,3 s, baja en ~3 s
        return std::tanh(x * (0.35f / ref_) * gain_);
    }

private:
    float e_ = 0, ref_ = 0.02f, gain_ = 1.0f;
};

}  // namespace ds5
