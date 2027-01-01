#if __has_include(<JuceHeader.h>)
    #include <JuceHeader.h>
#else
    #include <juce_audio_processors/juce_audio_processors.h>
    #include <juce_audio_utils/juce_audio_utils.h>
    #include <juce_dsp/juce_dsp.h>
#endif
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>
#include <array>
#include <algorithm>
#include <initializer_list>
#include <memory>

// ==============================================================================
// CROSSFIRE AMP PLUGIN - AUTHENTIC '68 AB763 EDITION (v9.5.0 — CIRCUIT-ACCURATE OVERHAUL)
// Dedicated Flagship: '68 AB763 SupaDupa Reverb (40W Fixed-Bias 6L6GC, 4x10" CTS)
//                     + Authentic Cesar Diaz Mod (Pulled V1, SS Rectifier, Tremolo Bypass)
//                     + Phase-Safe True Stereo Studio Room
//
// v9.5.0 Schematic-Level Circuit Overhaul (Eliminating Artificial Upper-Mid Glare):
//   1. Silverface78ToneStack: Restored authentic AB763 C3 = 0.047uF mid cap, Rs = 38.5k,
//      consistent Fender 30% audio tapers (1.70), and exact tan() SVF prewarping.
//   2. VolumeAndBrightStage: Modeled exact 2nd-order passive RC network including V2B's
//      120pF Miller capacitance loading the 1M Volume wiper (variable 5-10 kHz LPF when
//      Bright OFF, physically accurate Cb/(Cb+Cm) ceiling when Bright ON).
//   3. DryReverbShimmer: Replaced un-terminated +3.05 dB boost with exact AB763
//      (3.3M // 10pF) into (220k // 130pF V4B Miller) lead-lag network (+1.16 dB shelf).
//   4. Authentic Cesar Diaz Mod: Fixed V2B to pulled-V1 solo 820R//25uF (hotter bias, full
//      lows — removed bogus 86.7 Hz bass cut), authentic V4B->PI 220k unshunted 9.5 kHz
//      Miller rolloff, 68k single input stopper, and 34 Hz PI coupling HPF.
//   5. TriodeStageZDF & PowerAmpStage: Natural 12AX7 thermal grid knee (eps=0.018),
//      authentic 40W Schumacher 022848 OT 11.5 kHz HF rolloff, and voice-coil inductive
//      high-shelf reactive load (replacing resonant 2.6 kHz peaking bell).
//   6. DynamicSpeakerStage: Revoiced 4x10" CTS open-back EQ to eliminate double mid-scoop
//      and stacked 2-4 kHz peaks; warmed cone breakup band (1.4-2.8 kHz).
//
// v9.4.1 Headroom & Breakup Calibration (Fixing v9.4 Overly Wide Headroom):
//   1. TriodeStageZDF:
//      - Lowered linear knee (0.28 -> 0.08) + tightened V2A/V2B/V4B plate headroom
//        and grid-conduction thresholds so raw 12AX7 grit kicks in naturally at VOL 5..6.
//      - Kept sharp forward grid knee (eps=0.005) and opened Miller cutoffs (20..25 kHz).
//   2. PowerAmpStage (70W UL Dual 6L6GC):
//      - Brought 6L6GC kneeT back into musical crunch range (0.16 Stock / 0.10 Mod)
//        and restored hot PI/power-tube drive (2.58 / 2.72) while keeping tight
//        fixed-bias Class-AB1 snap (kAbOverlapSq = 0.032) and 18.5 kHz OT HF leak.
//   3. Original '78 Silverface 880x345 UI & zero-latency 4x10" CTS / Pure DI preserved.
//
// v9.4.2 Analog Safety & Pedal-Headroom Consolidation Patch:
//   1. TriodeStageZDF: Removed unused biasOffset calculation & member variable.
//   2. VolumeAndBrightStage: Removed 0.03 floor so Volume 1.0 fully mutes (incl. Bright ON).
//   3. DispersiveSpringReverb1x: b3/invB3-scaled monotonic H2 (x * tanh(x)) to prevent
//      wavefolding + 80 Hz driver AC-coupling HPF & 120 Hz tank output HPF to kill DC buildup.
//   4. DynamicSpeakerStage: Expanded kReflBufSize 1024 -> 2048 for 192 kHz ER accuracy,
//      and replaced quadratic H2 in cone breakup / console iron with monotonic x * tanh(x).
// ==============================================================================
namespace VintageAmpDSP
{
    constexpr double kPi  = 3.14159265358979323846;
    constexpr double kLn2 = 0.69314718055994530942;

    inline double flushDenormal(double x) noexcept
    {
        return (std::abs(x) < 1.0e-18) ? 0.0 : x;
    }

    inline float flushDenormalF(float x) noexcept
    {
        return (std::abs(x) < 1.0e-18f) ? 0.0f : x;
    }

    inline double timeConstantToAlpha(double tauSeconds, double sampleRate) noexcept
    {
        return 1.0 - std::exp(-1.0 / std::max(1.0, tauSeconds * sampleRate));
    }

    // --------------------------------------------------------------------------
    // L1-Resident Centered Cubic Taylor LUT for Exact 1st-Order ADAA tanh(x)
    // Strictly NaN/Inf-safe.
    // --------------------------------------------------------------------------
    struct AdaaTanhLUT
    {
        struct Entry
        {
            double f1;    // ln(cosh(x)) = x + log1p(exp(-2x)) - ln(2)
            double th;    // tanh(x)
            double sech2; // 1 - tanh^2(x)
        };

        static constexpr int    kNumEntries = 512;
        static constexpr double kMaxX       = 12.0;
        static constexpr double kStep       = kMaxX / static_cast<double>(kNumEntries);
        static constexpr double kInvStep    = static_cast<double>(kNumEntries) / kMaxX;
        static constexpr double kOneThird   = 1.0 / 3.0;

        std::array<Entry, kNumEntries + 1> entries {};

        AdaaTanhLUT() noexcept
        {
            for (int i = 0; i <= kNumEntries; ++i)
            {
                const double x  = static_cast<double>(i) * kStep;
                const double th = std::tanh(x);
                entries[static_cast<size_t>(i)] = {
                    x + std::log1p(std::exp(-2.0 * x)) - kLn2,
                    th,
                    1.0 - th * th
                };
            }
        }

        static const Entry* getTable() noexcept
        {
            static const AdaaTanhLUT instance;
            return instance.entries.data();
        }

        static inline double evalF1(double x, const Entry* lut) noexcept
        {
            if (!std::isfinite(x))
                return 0.0;
            const double ax = std::abs(x);
            if (ax >= kMaxX)
                return ax - kLn2;

            const int idx = std::clamp(static_cast<int>(ax * kInvStep + 0.5), 0, kNumEntries);
            const double d = ax - static_cast<double>(idx) * kStep;
            const auto& e = lut[idx];
            return e.f1 + d * (e.th + d * e.sech2 * (0.5 - kOneThird * d * e.th));
        }

        static inline double evalTanh(double x, const Entry* lut) noexcept
        {
            if (!std::isfinite(x))
                return 0.0;
            const double ax = std::abs(x);
            if (ax >= kMaxX)
                return (x >= 0.0) ? 1.0 : -1.0;

            const int idx = std::clamp(static_cast<int>(ax * kInvStep + 0.5), 0, kNumEntries);
            const double d = ax - static_cast<double>(idx) * kStep;
            const auto& e = lut[idx];
            const double y = e.th + d * e.sech2 * (1.0 - d * e.th);
            return (x >= 0.0) ? y : -y;
        }
    };

    // --------------------------------------------------------------------------
    // 1st-Order ADAA Symmetric Hyperbolic Saturation (NaN-Safe LUT-Accelerated)
    // --------------------------------------------------------------------------
    class AdAaSymSat
    {
    public:
        void reset() noexcept
        {
            prevX  = 0.0;
            prevF  = 0.0;
            primed = false;
        }

        inline double process(double x, const AdaaTanhLUT::Entry* lut) noexcept
        {
            if (!std::isfinite(x))
                x = 0.0;
            const double f = AdaaTanhLUT::evalF1(x, lut);
            if (!primed)
            {
                primed = true;
                prevX  = x;
                prevF  = f;
                return AdaaTanhLUT::evalTanh(x, lut);
            }

            const double dx = x - prevX;
            const double y  = (std::abs(dx) < 1.0e-4)
                                ? AdaaTanhLUT::evalTanh(0.5 * (x + prevX), lut)
                                : (f - prevF) / dx;

            prevX = x;
            prevF = f;
            return y;
        }

    private:
        double prevX  = 0.0;
        double prevF  = 0.0;
        bool   primed = false;
    };

    // --------------------------------------------------------------------------
    // High-Linearity C2-Smooth Linear-to-Tanh Clipper (Exact ADAA-1)
    // --------------------------------------------------------------------------
    struct AdaaLinearKnee
    {
        double xPrev  = 0.0;
        double f1Prev = 0.0;
        double tPrev  = 0.16;
        bool   primed = false;

        void reset() noexcept
        {
            xPrev  = 0.0;
            f1Prev = 0.0;
            tPrev  = 0.16;
            primed = false;
        }

        static inline double eval(double x, double t, const AdaaTanhLUT::Entry* lut) noexcept
        {
            if (!std::isfinite(x))
                return 0.0;
            const double ax = std::abs(x);
            if (ax <= t)
                return x;
            const double s = std::max(0.05, 1.0 - t);
            const double u = (ax - t) / s;
            return std::copysign(t + s * AdaaTanhLUT::evalTanh(u, lut), x);
        }

        static inline double antideriv(double x, double t, const AdaaTanhLUT::Entry* lut) noexcept
        {
            if (!std::isfinite(x))
                return 0.0;
            const double ax = std::abs(x);
            if (ax <= t)
                return 0.5 * ax * ax;
            const double s = std::max(0.05, 1.0 - t);
            const double u = (ax - t) / s;
            const double lc = AdaaTanhLUT::evalF1(u, lut);
            return 0.5 * t * t + t * (ax - t) + s * s * lc;
        }

        inline double process(double x, double kneeT, const AdaaTanhLUT::Entry* lut) noexcept
        {
            if (!std::isfinite(x))
                x = 0.0;
            const double t  = std::clamp(kneeT, 0.0, 0.85);
            const double f1 = antideriv(x, t, lut);
            if (!primed)
            {
                primed = true;
                xPrev  = x;
                f1Prev = f1;
                tPrev  = t;
                return eval(x, t, lut);
            }

            const double fPrevRef = (std::abs(t - tPrev) > 1.0e-7) ? antideriv(xPrev, t, lut) : f1Prev;
            const double dx = x - xPrev;
            const double y  = (std::abs(dx) > 1.0e-4)
                                ? (f1 - fPrevRef) / dx
                                : eval(0.5 * (x + xPrev), t, lut);

            xPrev  = x;
            f1Prev = f1;
            tPrev  = t;
            return y;
        }
    };

    // --------------------------------------------------------------------------
    // Asymmetric 12AX7 Plate Saturation / Soft-Cutoff Clipper (Exact C2 ADAA-1)
    //   + branch: firmer plate saturation (knee 0.14, limit 0.92)
    //   - branch: gentle Child-Langmuir soft cutoff (knee 0.02, limit 1.18)
    // --------------------------------------------------------------------------
    struct AdaaAsymTriode
    {
        static constexpr double kPosKnee  = 0.14;
        static constexpr double kPosLimit = 0.92;
        static constexpr double kPosSpan  = kPosLimit - kPosKnee;
        static constexpr double kInvPos   = 1.0 / kPosSpan;

        static constexpr double kNegKnee  = 0.02;
        static constexpr double kNegLimit = 1.18;
        static constexpr double kNegSpan  = kNegLimit - kNegKnee;
        static constexpr double kInvNeg   = 1.0 / kNegSpan;

        double xPrev  = 0.0;
        double f1Prev = 0.0;
        bool   primed = false;

        void reset() noexcept
        {
            xPrev  = 0.0;
            f1Prev = 0.0;
            primed = false;
        }

        static inline double eval(double x, const AdaaTanhLUT::Entry* lut) noexcept
        {
            if (!std::isfinite(x))
                return 0.0;
            if (x >= 0.0)
            {
                if (x <= kPosKnee)
                    return x;
                const double u = (x - kPosKnee) * kInvPos;
                return kPosKnee + kPosSpan * AdaaTanhLUT::evalTanh(u, lut);
            }
            const double ax = -x;
            if (ax <= kNegKnee)
                return x;
            const double u = (ax - kNegKnee) * kInvNeg;
            return -(kNegKnee + kNegSpan * AdaaTanhLUT::evalTanh(u, lut));
        }

        static inline double antideriv(double x, const AdaaTanhLUT::Entry* lut) noexcept
        {
            if (!std::isfinite(x))
                return 0.0;
            if (x >= 0.0)
            {
                if (x <= kPosKnee)
                    return 0.5 * x * x;
                const double u  = (x - kPosKnee) * kInvPos;
                const double lc = AdaaTanhLUT::evalF1(u, lut);
                return 0.5 * kPosKnee * kPosKnee + kPosKnee * (x - kPosKnee) + kPosSpan * kPosSpan * lc;
            }
            const double ax = -x;
            if (ax <= kNegKnee)
                return 0.5 * ax * ax;
            const double u  = (ax - kNegKnee) * kInvNeg;
            const double lc = AdaaTanhLUT::evalF1(u, lut);
            return 0.5 * kNegKnee * kNegKnee + kNegKnee * (ax - kNegKnee) + kNegSpan * kNegSpan * lc;
        }

        static inline double slopeAt(double x) noexcept
        {
            if (!std::isfinite(x))
                return 1.0;
            if (x >= 0.0)
            {
                if (x <= kPosKnee)
                    return 1.0;
                const double th = std::tanh((x - kPosKnee) * kInvPos);
                return std::max(0.25, 1.0 - th * th);
            }
            const double ax = -x;
            if (ax <= kNegKnee)
                return 1.0;
            const double th = std::tanh((ax - kNegKnee) * kInvNeg);
            return std::max(0.25, 1.0 - th * th);
        }

        inline double process(double x, const AdaaTanhLUT::Entry* lut) noexcept
        {
            if (!std::isfinite(x))
                x = 0.0;
            const double f1 = antideriv(x, lut);
            if (!primed)
            {
                primed = true;
                xPrev  = x;
                f1Prev = f1;
                return eval(x, lut);
            }

            const double dx = x - xPrev;
            const double y  = (std::abs(dx) > 1.0e-4)
                                ? (f1 - f1Prev) / dx
                                : eval(0.5 * (x + xPrev), lut);

            xPrev  = x;
            f1Prev = f1;
            return y;
        }
    };

    // Transparent emergency-only output ceiling (leaves 0..0.94 / -0.54 dBFS 100% untouched)
    inline double transparentCeiling(double x) noexcept
    {
        if (!std::isfinite(x))
            return 0.0;
        constexpr double kThresh = 0.94;
        constexpr double kLimit  = 0.992;
        const double ax = std::abs(x);
        if (ax <= kThresh)
            return x;
        const double excess = (ax - kThresh) / (kLimit - kThresh);
        const double shaped = kThresh + (kLimit - kThresh) * std::tanh(excess);
        return (x >= 0.0) ? shaped : -shaped;
    }

    // Standardized Studio Hi-Z Input Calibration (+9.0 dB)
    constexpr double kHiZInputCalibrationGain = 2.8183829;

    inline double computeMasterGain(double masterDial) noexcept
    {
        return std::pow(std::clamp(masterDial, 0.0, 10.0) / 10.0, 1.35) * 1.32;
    }

    // --------------------------------------------------------------------------
    // Multi-Stage B+1..B+4 RC Decoupling Power Supply Ladder (1x Base Rate)
    // --------------------------------------------------------------------------
    class MultiStageBPlusLadder
    {
    public:
        void prepare(double baseFs) noexcept
        {
            auto coeff = [baseFs](double ms)
            {
                return 1.0 - std::exp(-1.0 / std::max(1.0, (ms * 0.001) * baseFs));
            };

            // Stock: 5AR4 진공관 정류기 (쫀득한 새그 & 느긋한 회복)
            // Mod:   실리콘 다이오드 플러그인 교체 (단단하고 빠른 펀치)
            sfAtk1  = coeff(14.0);  sfRel1  = coeff(165.0);
            modAtk1 = coeff(11.0);  modRel1 = coeff(140.0);

            b2Atk = coeff(14.0);  b2Rel = coeff(110.0);
            b3Atk = coeff(24.0);  b3Rel = coeff(145.0);
            b4Atk = coeff(40.0);  b4Rel = coeff(190.0);

            const double wRip = 2.0 * kPi * 120.0 / std::max(8000.0, baseFs);
            ripDCos = std::cos(wRip);
            ripDSin = std::sin(wRip);
            reset();
        }

        void reset(bool crossfireMod = false) noexcept
        {
            sag1 = sag2 = sag3 = sag4 = 0.0;
            ripCos = 1.0; ripSin = 0.0; ripRenorm = 0u;
            const double nom = crossfireMod ? 1.05 : 0.95;
            b1 = b2 = b3 = nom;
            b4 = nom * (crossfireMod ? 1.07 : 1.00);
        }

        void sanitize() noexcept
        {
            sag1 = flushDenormal(sag1);
            sag2 = flushDenormal(sag2);
            sag3 = flushDenormal(sag3);
            sag4 = flushDenormal(sag4);
        }

        inline void step(double powerCurrentDemand, bool crossfireMod) noexcept
        {
            const double load = std::isfinite(powerCurrentDemand) ? std::clamp(powerCurrentDemand, 0.0, 1.0) : 0.0;
            const double nominalRail = crossfireMod ? 1.05 : 0.95;

            const double target1 = (crossfireMod ? 0.038 : 0.115) * load;
            const double atk1 = crossfireMod ? modAtk1 : sfAtk1;
            const double rel1 = crossfireMod ? modRel1 : sfRel1;
            sag1 += ((target1 > sag1) ? atk1 : rel1) * (target1 - sag1);

            const double target2 = (crossfireMod ? 0.65 : 0.78) * sag1
                                 + (crossfireMod ? 0.025 : 0.042) * load;
            sag2 += ((target2 > sag2) ? b2Atk : b2Rel) * (target2 - sag2);

            const double target3 = 0.62 * sag2;
            sag3 += ((target3 > sag3) ? b3Atk : b3Rel) * (target3 - sag3);

            const double target4 = 0.42 * sag3;
            sag4 += ((target4 > sag4) ? b4Atk : b4Rel) * (target4 - sag4);

            const double v1PulledLift = crossfireMod ? 1.07 : 1.00;

            const double nextRC = ripCos * ripDCos - ripSin * ripDSin;
            const double nextRS = ripSin * ripDCos + ripCos * ripDSin;
            ripCos = nextRC; ripSin = nextRS;
            if ((++ripRenorm & 1023u) == 0u)
            {
                const double invM = 0.5 * (3.0 - (ripCos * ripCos + ripSin * ripSin));
                ripCos *= invM; ripSin *= invM;
            }
            const double ripWave  = ripSin + 0.26 * (2.0 * ripSin * ripCos);
            const double ripDepth = (crossfireMod ? 0.0050 : 0.0140) * load;

            b1 = std::max(0.62, nominalRail * (1.0 - sag1) * (1.0 - ripDepth * ripWave));
            b2 = std::max(0.62, nominalRail * (1.0 - sag2) * (1.0 - 0.72 * ripDepth * ripWave));
            b3 = std::max(0.65, nominalRail * (1.0 - sag3));
            b4 = std::max(0.70, nominalRail * v1PulledLift * (1.0 - sag4));
        }

        double b1 = 1.04;
        double b2 = 1.04;
        double b3 = 1.04;
        double b4 = 1.04;

    private:
        double sfAtk1  = 0.0022, sfRel1  = 0.00018;
        double modAtk1 = 0.0013, modRel1 = 0.00010;
        double b2Atk = 0.0017, b2Rel = 0.00022;
        double b3Atk = 0.00095, b3Rel = 0.00016;
        double b4Atk = 0.00055, b4Rel = 0.00012;
        double sag1 = 0.0, sag2 = 0.0, sag3 = 0.0, sag4 = 0.0;
        double ripCos = 1.0, ripSin = 0.0, ripDCos = 1.0, ripDSin = 0.0;
        uint32_t ripRenorm = 0u;
    };

    // --------------------------------------------------------------------------
    // Analog-Accurate Input Grid Stopper RC (TPT 1-Pole LPF @ OS Rate)
    // cMiller = 82pF for crisp Strat pick-attack transient preservation
    // --------------------------------------------------------------------------
    class InputGridStopper
    {
    public:
        void prepare(double sampleRate, uint32_t seedOffset = 0u)
        {
            fs = std::max(8000.0, sampleRate);
            constexpr double cMiller = 120e-12; // 12AX7A Cin (~105pF) + socket stray (~15pF)
            const double w34k  = 1.0 / (34000.0 * cMiller); // Stock Input 1 (68k || 68k = 34k -> ~39 kHz)
            const double w68k  = 1.0 / (68000.0 * cMiller); // Diaz Mod single 68k stopper (~19.5 kHz)
            const double k34   = std::tan(std::min(w34k / (2.0 * fs), 1.45));
            const double k68   = std::tan(std::min(w68k / (2.0 * fs), 1.45));
            g34k  = k34 / (1.0 + k34);
            g100k = k68 / (1.0 + k68);

            const double kNoise = std::tan(std::min(kPi * 2600.0 / fs, 1.45));
            noiseLpG = kNoise / (1.0 + kNoise);
            const double wHum = 2.0 * kPi * 60.0 / fs;
            humDCos = std::cos(wHum);
            humDSin = std::sin(wHum);

            noiseSeed = 0x13579bdfu ^ (seedOffset * 0x9e3779b9u);
            if (noiseSeed == 0u) noiseSeed = 0x13579bdfu;
            reset();
        }

        void reset() noexcept
        {
            lpState = 0.0;
            noiseLpState = 0.0;
            humCos = 1.0; humSin = 0.0; humRenorm = 0u;
        }

        void sanitize() noexcept
        {
            lpState      = flushDenormal(lpState);
            noiseLpState = flushDenormal(noiseLpState);
        }

        inline double processSample(double x, bool useDiaz100k) noexcept
        {
            if (!std::isfinite(x))
                return 0.0;

            noiseSeed ^= noiseSeed << 13;
            noiseSeed ^= noiseSeed >> 17;
            noiseSeed ^= noiseSeed << 5;
            const double white = (static_cast<double>(noiseSeed & 0x00ffffffu) * (1.0 / 8388608.0)) - 1.0;
            const double vN = (white - noiseLpState) * noiseLpG;
            const double warmNoise = vN + noiseLpState;
            noiseLpState = warmNoise + vN;

            const double nextHC = humCos * humDCos - humSin * humDSin;
            const double nextHS = humSin * humDCos + humCos * humDSin;
            humCos = nextHC; humSin = nextHS;
            if ((++humRenorm & 2047u) == 0u)
            {
                const double invM = 0.5 * (3.0 - (humCos * humCos + humSin * humSin));
                humCos *= invM; humSin *= invM;
            }
            const double microBreath = warmNoise * 1.4e-4 + humSin * 4.0e-5;

            const double safeX = std::clamp(x, -24.0, 24.0) + microBreath;
            const double g = useDiaz100k ? g100k : g34k;
            const double v = (safeX - lpState) * g;
            const double y = v + lpState;
            lpState = y + v;
            return y;
        }

    private:
        double fs = 192000.0;
        double g34k  = 0.35;
        double g100k = 0.16;
        double lpState = 0.0;
        double noiseLpG = 0.04, noiseLpState = 0.0;
        double humCos = 1.0, humSin = 0.0, humDCos = 1.0, humDSin = 0.0;
        uint32_t noiseSeed = 0x13579bdfu;
        uint32_t humRenorm = 0u;
    };

    // --------------------------------------------------------------------------
    // Exact Closed-Form Analytical ZDF 12AX7 Common-Cathode Triode Stage (v9.4.2)
    //   - Tightened linear knee (0.08) so grit & breakup arrive right at VOL 5..6
    //   - Sharp forward grid-conduction knee (eps=0.005) for raw 3rd/5th bite
    //   - Opened Miller LPF without heavy-drive rollback
    //   - Removed unused biasOffset calculation/member
    // --------------------------------------------------------------------------
    class TriodeStageZDF
    {
    public:

        void prepare(double sampleRate)
        {
            fs = sampleRate;

            const double kDc = std::tan(std::min(kPi * 16.0 / fs, 1.45));
            dcBlockG = kDc / (1.0 + kDc);

            const double rateScale = 192000.0 / std::max(44100.0, fs);
            baseChargeRate    = 0.00075 * rateScale;
            baseDischargeRate = 0.000044 * rateScale;
            cathAtk = std::exp(-1.0 / (0.012  * std::max(8000.0, fs)));
            cathRel = std::exp(-1.0 / (0.048  * std::max(8000.0, fs)));
            milAtk  = std::exp(-1.0 / (0.0004 * std::max(8000.0, fs)));
            milRel  = std::exp(-1.0 / (0.0035 * std::max(8000.0, fs)));

            cachedShelfFc   = -1.0;
            cachedMillerFc  = -1.0;
            cachedBiasRatio = -999.0;
            cachedGridCond  = -1.0;

            setCathodeShelf(4.24, 0.92, 1.0);
            setMillerCutoff(22500.0);
            setHeadroom(1.45, 0.72, true);
            setParameters(1.15, 0.14, 0.10);
            reset();
        }

        void setCathodeShelf(double fc, double lowGain, double highGain) noexcept
        {
            if (fc != cachedShelfFc)
            {
                cachedShelfFc = fc;
                const double k = std::tan(std::min(kPi * fc / fs, 1.45));
                shelfG = k / (1.0 + k);
            }
            shelfLowGain  = lowGain;
            shelfHighDiff = highGain - lowGain;
        }

        void setMillerCutoff(double fc) noexcept
        {
            if (fc != cachedMillerFc)
            {
                cachedMillerFc = fc;
                const double fLo = std::clamp(fc, 1000.0, fs * 0.40);
                const double fHi = std::clamp(fc * 1.30, fLo, fs * 0.43);
                const double kLo = std::tan(std::min(kPi * fLo / fs, 1.45));
                const double kHi = std::tan(std::min(kPi * fHi / fs, 1.45));
                millerG   = kLo / (1.0 + kLo);
                millerGHi = kHi / (1.0 + kHi);
            }
        }

        void setHeadroom(double plateHead, double gridThresh, bool allowCapBlocking) noexcept
        {
            plateHeadroom    = std::max(0.35, plateHead);
            invPlateHeadroom = 1.0 / plateHeadroom;
            gridThreshold    = std::max(0.15, gridThresh);
            enableBlocking   = allowCapBlocking;
            if (!enableBlocking)
                gridCapV = 0.0;
        }

        void setParameters(double driveAmount, double asymmetry, double gridBlockWeight) noexcept
        {
            drive = driveAmount;

            // v9.5.0: authentic 12AX7 thermal grid-cathode conduction knee (eps = 0.018)
            const double kCond = std::clamp(0.68 + 1.75 * gridBlockWeight, 0.50, 1.45);
            if (kCond != cachedGridCond)
            {
                cachedGridCond = kCond;
                constexpr double eps = 0.018;
                const double invOnePlusK = 1.0 / (1.0 + kCond);
                zdfC1   = (1.0 + 0.5 * kCond) * invOnePlusK;
                zdfC2   = (0.5 * kCond) * invOnePlusK;
                zdfKEps = (1.0 + kCond) * eps;
            }

            chargeCoeff    = std::clamp(baseChargeRate * (0.65 + 2.4 * gridBlockWeight), 1.0e-6, 0.25);
            dischargeCoeff = std::clamp(baseDischargeRate, 1.0e-7, 0.05);

            // + shift = hotter bias (closer to plate saturation), preserves authentic 12AX7 asymmetry
            const double newBiasRatio = std::clamp(asymmetry * 0.65, 0.0, 0.22);
            if (newBiasRatio != cachedBiasRatio)
            {
                cachedBiasRatio = newBiasRatio;
                biasRatio       = newBiasRatio;
                invSech2Bias    = 1.0 / AdaaAsymTriode::slopeAt(biasRatio);
            }
        }

        void reset() noexcept
        {
            dcLpState     = 0.0;
            shelfLpState  = 0.0;
            millerLpState = 0.0;
            gridCapV      = 0.0;
            cathBiasV     = 0.0;
            millerEnv     = 0.0;
            plateSat.reset();
        }

        void sanitize() noexcept
        {
            dcLpState     = flushDenormal(dcLpState);
            shelfLpState  = flushDenormal(shelfLpState);
            millerLpState = flushDenormal(millerLpState);
            gridCapV      = flushDenormal(gridCapV);
            cathBiasV     = flushDenormal(cathBiasV);
            millerEnv     = flushDenormal(millerEnv);
        }

        inline double processSample(double x, double rail, double invRail,
                                    const AdaaTanhLUT::Entry* lut) noexcept
        {
            if (!std::isfinite(x))
                x = 0.0;

            // 1. Inter-stage coupling cap (TPT 16 Hz HPF)
            const double vDc  = (x - dcLpState) * dcBlockG;
            const double dcLp = vDc + dcLpState;
            dcLpState = dcLp + vDc;
            const double acIn = x - dcLp;

            // 2. Authentic Cathode Bypass High-Shelf (TPT)
            const double vSh  = (acIn - shelfLpState) * shelfG;
            const double shLp = vSh + shelfLpState;
            shelfLpState = shLp + vSh;
            const double shapedIn = acIn * shelfLowGain + (acIn - shLp) * shelfHighDiff;

            // 3. Exact Analytical ZDF Forward Grid Conduction + Gentle Fender Rk//Ck Cathode Shift
            const double vin         = shapedIn * drive;
            const double effHeadroom = plateHeadroom * rail;
            const double vTarget     = vin - (enableBlocking ? gridCapV : 0.0) - cathBiasV * (effHeadroom * 0.09);
            const double vth         = gridThreshold * rail;
            const double u           = vTarget - vth;
            const double vgZero      = zdfC2 * (std::sqrt(vth * vth + zdfKEps) - vth);
            const double vg          = vth + zdfC1 * u - zdfC2 * std::sqrt(u * u + zdfKEps) + vgZero;

            // 4. Gentle Self-Limiting Grid Blocking (V2B/V4B only; disabled on Direct-Grid V2A!)
            if (enableBlocking)
            {
                const double ig = (vTarget > vg) ? (vTarget - vg) : 0.0;
                gridCapV += (chargeCoeff * 0.32) * ig - (dischargeCoeff * 1.65) * gridCapV;
                const double maxCap = 0.16 * rail;
                if (gridCapV < 0.0) gridCapV = 0.0;
                else if (gridCapV > maxCap) gridCapV = maxCap;
            }
            else
            {
                gridCapV = 0.0;
            }

            // 5. B+4 Rail-Coupled Asymmetric 12AX7 Plate Transfer (Exact C2 ADAA-1)
            const double vNorm         = vg * invPlateHeadroom * invRail;
            const double dynBiasOffset = AdaaAsymTriode::eval(biasRatio - cathBiasV * 0.09, lut);
            const double plateIn       = vNorm + biasRatio;
            const double plateOut      = (effHeadroom * invSech2Bias)
                                       * (plateSat.process(plateIn, lut) - dynBiasOffset);

            // Update Dynamic Cathode Cap Shift (Rk//Ck touch bloom)
            const double cathTarget = std::clamp(std::max(0.0, vNorm - 0.38) * 0.14, 0.0, 0.10);
            const double cathC      = (cathTarget > cathBiasV) ? cathAtk : cathRel;
            cathBiasV = cathC * cathBiasV + (1.0 - cathC) * cathTarget;

            // Dynamic Miller: opens smoothly on pick attack without rolling back under drive
            const double v2 = vNorm * vNorm;
            const double millerTarget = std::clamp((v2 * 0.85) / (1.0 + 0.12 * v2), 0.0, 1.0);
            const double milC         = (millerTarget > millerEnv) ? milAtk : milRel;
            millerEnv = milC * millerEnv + (1.0 - milC) * millerTarget;

            // 6. Dynamic Per-Stage Miller Capacitance LPF (never drops below base cutoff)
            const double dynMillerG = std::clamp(millerG + millerEnv * (millerGHi - millerG), millerG, millerGHi);
            const double vMil       = (plateOut - millerLpState) * dynMillerG;
            const double out        = vMil + millerLpState;
            millerLpState = out + vMil;
            return -out;
        }

    private:
        double fs = 192000.0;
        double dcBlockG = 0.00026;
        double cachedShelfFc = -1.0;
        double shelfG = 0.001;
        double shelfLowGain = 0.92;
        double shelfHighDiff = 0.08;

        double cachedMillerFc = -1.0;
        double millerG = 0.24, millerGHi = 0.34;
        double cathAtk = 0.999, cathRel = 0.9998, cathBiasV = 0.0;
        double milAtk  = 0.985, milRel  = 0.996,  millerEnv = 0.0;

        double plateHeadroom    = 1.45;
        double invPlateHeadroom = 1.0 / 1.45;
        double gridThreshold    = 0.72;
        bool   enableBlocking   = true;

        double baseChargeRate    = 0.00075;
        double baseDischargeRate = 0.000044;
        double chargeCoeff       = 0.00075;
        double dischargeCoeff    = 0.000044;

        double cachedGridCond  = -1.0;
        double zdfC1 = 0.80, zdfC2 = 0.20, zdfKEps = 0.04;

        double cachedBiasRatio = -999.0;
        double biasRatio       = -0.14;
        double invSech2Bias    = 1.020;

        double dcLpState     = 0.0;
        double shelfLpState  = 0.0;
        double millerLpState = 0.0;
        double gridCapV      = 0.0;

        double drive = 1.15;
        AdaaAsymTriode plateSat;
    };

    // --------------------------------------------------------------------------
    // Exact '78 Silverface Passive FMV Tone Stack (Cubic-Factored TPT 1-Pole +
    // Cytomic TPT SVF: Zero Precision Loss, Zero Zipper Noise)
    // --------------------------------------------------------------------------
    class Silverface78ToneStack
    {
    public:
        void prepare(double sampleRate)
        {
            fs = sampleRate;
            coeffSmoothAlpha = timeConstantToAlpha(0.005, fs);

            dirty = true;
            reset();
            updateCoefficients(0.55, 0.28, 0.17, false, true);
        }

        void reset() noexcept
        {
            hpState = 0.0;
            svfIc1  = 0.0;
            svfIc2  = 0.0;
        }

        void sanitize() noexcept
        {
            hpState = flushDenormal(hpState);
            svfIc1  = flushDenormal(svfIc1);
            svfIc2  = flushDenormal(svfIc2);
        }

        double getOutputImpedance() const noexcept { return equivOutZ; }

        void updateCoefficients(double treble, double middle, double bass,
                                bool crossfireMod, bool snap = false) noexcept
        {
            if (!dirty && !snap
                && treble == lastT && middle == lastM && bass == lastB
                && crossfireMod == lastMod)
            {
                return;
            }

            dirty   = false;
            lastT   = treble;
            lastM   = middle;
            lastB   = bass;
            lastMod = crossfireMod;

            // Authentic Fender CTS 30% audio taper (Treble/Bass) & Linear 10k Middle (identical Stock & Mod)
            (void)crossfireMod;
            constexpr double tExp = 1.70;
            constexpr double mExp = 1.00;
            constexpr double bExp = 1.70;

            const double t = std::pow(std::clamp(treble, 0.001, 0.999), tExp);
            const double m = std::pow(std::clamp(middle, 0.001, 0.999), mExp);
            const double b = std::pow(std::clamp(bass,   0.001, 0.999), bExp);

            constexpr double Rs = 38500.0; // V2A 12AX7A plate output Z (100k || 62.5k)
            constexpr double RL = 1000000.0;
            constexpr double R1 = 100000.0;
            constexpr double R2 = 250000.0;
            constexpr double R3 = 250000.0;

            const double Rt1 = R2 * (1.0 - t);
            const double Rt2 = R2 * t;
            const double Rb  = R3 * b;
            const double Rm  = 10000.0 * m;

            constexpr double C1 = 250e-12;
            constexpr double C2 = 0.1e-6;
            constexpr double C3 = 0.047e-6; // Authentic '68 AB763 Super Reverb Vibrato Ch mid cap (C17 = 0.047uF)

            const double Rbm = Rb + Rm;
            const double Rt  = R2;

            const double b1 = RL * (C1 * (Rbm + Rt2) + C2 * Rbm + C3 * Rm);
            const double b2 = RL * (C1 * C2 * (R1 * (Rbm + Rt2) + Rbm * Rt)
                                  + C1 * C3 * (R1 * (Rbm + Rt2) + Rb * Rm + Rm * Rt)
                                  + C2 * C3 * (Rb * Rm));
            const double b3 = RL * C1 * C2 * C3 * Rb * (R1 * (Rm + Rt2) + Rm * Rt);

            auto calcDenom = [&](double rl) noexcept -> std::array<double, 4>
            {
                const double d0 = rl + Rbm + Rt2;
                const double k1 = rl * (Rbm + Rs + Rt) + (Rbm + Rt2) * (Rs + Rt1);
                const double k2 = R1 * d0 + rl * (Rbm + Rs) + (Rbm + Rt2) * Rs + Rt2 * Rbm;
                const double k3 = R1 * d0 + (Rm + Rs) * (rl + Rb + Rt2) + Rm * Rs;
                const double d1 = C1 * k1 + C2 * k2 + C3 * k3;

                const double d2_12 = R1 * k1 + Rt * (rl * (Rbm + Rs) + Rbm * Rs) + Rt1 * Rt2 * (Rbm + Rs);
                const double d2_13 = R1 * k1 + (Rm + Rs) * (rl * Rt + Rb * (rl + Rt1) + Rt1 * Rt2)
                                   + Rb * Rm * Rs + Rm * Rs * Rt;
                const double d2_23 = Rb * (R1 * (rl + Rm + Rt2) + (Rm + Rs) * (rl + Rt2) + Rm * Rs);
                const double d2    = C1 * C2 * d2_12 + C1 * C3 * d2_13 + C2 * C3 * d2_23;

                const double d3 = C1 * C2 * C3 * Rb * (R1 * (rl * (Rm + Rs + Rt) + (Rm + Rt2) * (Rs + Rt1))
                                                     + Rt * (rl * (Rm + Rs) + Rm * Rs)
                                                     + Rt1 * Rt2 * (Rm + Rs));
                return { d0, d1, d2, d3 };
            };

            const auto a = calcDenom(RL);
            const double a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3];

            // 3.5 kHz 기준 테브난 등가 출력 임피던스 |Zout(jw)| (120pF Bright 연동용)
            {
                const auto q = calcDenom(0.0);
                constexpr double invRL = 1.0 / RL;
                const double p0 = (a0 - q[0]) * invRL;
                const double p1 = (a1 - q[1]) * invRL;
                const double p2 = (a2 - q[2]) * invRL;
                const double p3 = (a3 - q[3]) * invRL;

                constexpr double wRef  = 2.0 * kPi * 3500.0;
                constexpr double wRef2 = wRef * wRef;
                const double qRe = q[0] - q[2] * wRef2;
                const double qIm = wRef * (q[1] - q[3] * wRef2);
                const double pRe = p0 - p2 * wRef2;
                const double pIm = wRef * (p1 - p3 * wRef2);

                const double zMag = std::sqrt((qRe * qRe + qIm * qIm) / std::max(1.0e-30, pRe * pRe + pIm * pIm));
                equivOutZ = std::clamp(zMag, 5000.0, 220000.0);
            }

            const double invA3 = 1.0 / std::max(a3, 1e-30);
            const double c2 = a2 * invA3;
            const double c1 = a1 * invA3;
            const double c0 = a0 * invA3;

            const double c2Div3 = c2 / 3.0;
            const double p = std::min(-1e-12, c1 - c2 * c2Div3);
            const double q = (2.0 * c2Div3 * c2Div3 * c2Div3) - (c2Div3 * c1) + c0;
            const double mag = 2.0 * std::sqrt(-p / 3.0);
            const double cosArg = std::clamp((3.0 * q) / (p * mag), -1.0, 1.0);
            const double theta = std::acos(cosArg) / 3.0;

            double roots[3] = {
                mag * std::cos(theta) - c2Div3,
                mag * std::cos(theta - 2.0 * kPi / 3.0) - c2Div3,
                mag * std::cos(theta - 4.0 * kPi / 3.0) - c2Div3
            };

            for (int r = 0; r < 3; ++r)
            {
                double s = roots[r];
                for (int iter = 0; iter < 3; ++iter)
                {
                    const double f  = ((s + c2) * s + c1) * s + c0;
                    const double df = (3.0 * s + 2.0 * c2) * s + c1;
                    if (std::abs(df) > 1e-18)
                        s -= f / df;
                }
                roots[r] = std::max(1.0, -s);
            }

            std::sort(roots, roots + 3);
            const double w1 = roots[0];
            const double w2 = roots[1];
            const double w3 = roots[2];

            const double kHp = std::tan(std::min(w1 / (2.0 * fs), 1.45));
            tHpG = kHp / (1.0 + kHp);

            const double w0    = std::sqrt(w2 * w3);
            const double svfK  = (w2 + w3) / std::max(w0, 1e-6);
            const double svfG  = std::tan(std::min(w0 / (2.0 * fs), 1.45));
            const double invB3 = 1.0 / std::max(b3, 1e-30);
            const double d1 = b2 * invB3;
            const double d0 = b1 * invB3;

            tSvfG   = svfG;
            tSvfK   = svfK;
            tSvfCbp = d1 / std::max(w0, 1e-6);
            tSvfClp = d0 / std::max(w0 * w0, 1e-6);

            constexpr double kMakeupGain = 24.5;
            tGainInf = (b3 * invA3) * kMakeupGain;

            if (snap)
            {
                hpG     = tHpG;
                svfGAct = tSvfG;
                svfKAct = tSvfK;
                svfCbp  = tSvfCbp;
                svfClp  = tSvfClp;
                gainInf = tGainInf;
            }
        }

        inline double processSample(double x0) noexcept
        {
            if (!std::isfinite(x0))
                x0 = 0.0;

            hpG     += coeffSmoothAlpha * (tHpG     - hpG);
            svfGAct += coeffSmoothAlpha * (tSvfG    - svfGAct);
            svfKAct += coeffSmoothAlpha * (tSvfK    - svfKAct);
            svfCbp  += coeffSmoothAlpha * (tSvfCbp  - svfCbp);
            svfClp  += coeffSmoothAlpha * (tSvfClp  - svfClp);
            gainInf += coeffSmoothAlpha * (tGainInf - gainInf);

            const double vHp = (x0 - hpState) * hpG;
            const double lp1 = vHp + hpState;
            hpState = lp1 + vHp;
            const double s1Out = x0 - lp1;

            const double a1 = 1.0 / (1.0 + svfGAct * (svfGAct + svfKAct));
            const double a2 = svfGAct * a1;
            const double a3 = svfGAct * a2;

            const double v3 = s1Out - svfIc2;
            const double v1 = a1 * svfIc1 + a2 * v3;
            const double v2 = svfIc2 + a2 * svfIc1 + a3 * v3;
            svfIc1 = 2.0 * v1 - svfIc1;
            svfIc2 = 2.0 * v2 - svfIc2;

            const double hp2 = s1Out - svfKAct * v1 - v2;
            return (hp2 + svfCbp * v1 + svfClp * v2) * gainInf;
        }

    private:
        double fs = 192000.0;
        double coeffSmoothAlpha = 0.001;
        bool dirty = true;
        double lastT = -1.0, lastM = -1.0, lastB = -1.0;
        bool lastMod = false;

        double hpG = 0.001, tHpG = 0.001;
        double svfGAct = 0.01, tSvfG = 0.01;
        double svfKAct = 2.5,  tSvfK = 2.5;
        double svfCbp = 1.0,   tSvfCbp = 1.0;
        double svfClp = 1.0,   tSvfClp = 1.0;
        double gainInf = 1.0,  tGainInf = 1.0;

        double hpState = 0.0;
        double svfIc1 = 0.0, svfIc2 = 0.0;
        double equivOutZ = 82000.0;
    };

    // --------------------------------------------------------------------------
    // Post-Tone-Stack 1M Audio Volume Pot + Authentic 120pF Bright Switch
    // + Exact V2B 120pF Miller Capacitance Loading (Factored 2-Pole TPT)
    //
    // Circuit: Vin --Rs-- (Rtop || Cb) -- Wiper(V2B Grid) -- (Rbot || Cm) -- GND
    //   - Bright OFF: Exact variable-cutoff Miller LPF (~6.9 kHz @ Vol 6, ~4.9 kHz @ Vol 8)
    //   - Bright ON : Exact Cb/(Cb+Cm) capacitive ceiling + Rs HF rolloff (no artificial glare)
    //   - Volume 1.0: Clean full mute (including Bright ON)
    // --------------------------------------------------------------------------
    class VolumeAndBrightStage
    {
    public:
        void prepare(double sampleRate)
        {
            fs = std::max(8000.0, sampleRate);
            smoothAlpha = timeConstantToAlpha(0.008, fs);
            dirty = true;
            reset();
            setTarget(0.55, false, false, 82000.0, true);
        }

        void reset() noexcept
        {
            lp1State = 0.0;
            lp2State = 0.0;
        }

        void sanitize() noexcept
        {
            lp1State = flushDenormal(lp1State);
            lp2State = flushDenormal(lp2State);
        }

        void setTarget(double volumeNorm, bool brightOn,
                       bool crossfireMod, double sourceZ = 82000.0,
                       bool snap = false) noexcept
        {
            if (dirty || snap
                || volumeNorm != lastVol || brightOn != lastBright
                || crossfireMod != lastMod
                || std::abs(sourceZ - lastSourceZ) > 1.0)
            {
                dirty       = false;
                lastVol     = volumeNorm;
                lastBright  = brightOn;
                lastMod     = crossfireMod;
                lastSourceZ = sourceZ;

                (void)crossfireMod;
                const double vClamped = std::clamp(volumeNorm, 0.0, 1.0);
                // Vintage CTS 1M Audio (Log) pot curve (~19% @ noon)
                const double alpha = std::pow(vClamped, 2.35);

                constexpr double Rp = 1000000.0;
                const double     Rs = std::clamp(sourceZ, 5000.0, 220000.0);
                const double     Cb = brightOn ? 120.0e-12 : 0.0;
                constexpr double Cm = 120.0e-12; // V2B 12AX7A Miller capacitance + socket stray
                const double Rtop = Rp * (1.0 - alpha);
                const double Rbot = Rp * alpha;

                const double gDc = Rbot / (Rs + Rp);

                // C1-smooth prewarped TPT pole mapping (exact tan() up to fs/4, monotonic -> 1.0 above)
                auto omegaToTptG = [this](double wp) noexcept -> double
                {
                    if (wp >= 1.0e11)
                        return 1.0;
                    const double x = wp / (2.0 * fs);
                    constexpr double kPiOver4 = 0.7853981633974483;
                    const double k = (x < kPiOver4) ? std::tan(x) : (1.0 + 2.0 * (x - kPiOver4));
                    return k / (1.0 + k);
                };

                if (gDc <= 1.0e-12)
                {
                    tDcGain  = 0.0;
                    tHp1Gain = 0.0;
                    tLp1G    = 1.0;
                    tLp2G    = 1.0;
                }
                else
                {
                    const double a0 = Rs + Rp;
                    const double a1 = Rtop * Cb * (Rs + Rbot) + Rbot * Cm * (Rs + Rtop);
                    const double a2 = Rs * Rtop * Rbot * Cb * Cm;

                    tDcGain = gDc;

                    if (a2 > 1.0e-30)
                    {
                        const double disc = std::sqrt(std::max(0.0, a1 * a1 - 4.0 * a0 * a2));
                        const double p1   = (2.0 * a0) / (a1 + disc);
                        const double p2   = (a1 + disc) / (2.0 * a2);
                        tHp1Gain = gDc * (p1 * Rtop * Cb - 1.0);
                        tLp1G    = omegaToTptG(p1);
                        tLp2G    = omegaToTptG(p2);
                    }
                    else
                    {
                        // Bright OFF or Volume maxed: exact 1-pole Miller LPF
                        const double p1 = a0 / std::max(a1, 1.0e-30);
                        tHp1Gain = -gDc;
                        tLp1G    = omegaToTptG(p1);
                        tLp2G    = 1.0;
                    }
                }

                if (snap)
                {
                    dcGain  = tDcGain;
                    hp1Gain = tHp1Gain;
                    lp1G    = tLp1G;
                    lp2G    = tLp2G;
                }
            }
        }

        inline double processSample(double x0) noexcept
        {
            if (!std::isfinite(x0))
                x0 = 0.0;

            dcGain  += smoothAlpha * (tDcGain  - dcGain);
            hp1Gain += smoothAlpha * (tHp1Gain - hp1Gain);
            lp1G    += smoothAlpha * (tLp1G    - lp1G);
            lp2G    += smoothAlpha * (tLp2G    - lp2G);

            // Stage 1: Exact lead-lag (gDc * (1 + s/wz) / (1 + s/p1))
            const double v1  = (x0 - lp1State) * lp1G;
            const double lp1 = v1 + lp1State;
            lp1State         = lp1 + v1;
            const double s1  = x0 * dcGain + (x0 - lp1) * hp1Gain;

            // Stage 2: Secondary high-frequency pole (1 / (1 + s/p2))
            const double v2  = (s1 - lp2State) * lp2G;
            const double lp2 = v2 + lp2State;
            lp2State         = lp2 + v2;
            return lp2;
        }

    private:
        double fs = 192000.0;
        double smoothAlpha = 0.0006;
        bool dirty = true;
        double lastVol = -1.0;
        double lastSourceZ = -1.0;
        bool lastBright = false, lastMod = false;

        double dcGain = 0.20, hp1Gain = -0.20, lp1G = 0.15, lp2G = 1.0;
        double tDcGain = 0.20, tHp1Gain = -0.20, tLp1G = 0.15, tLp2G = 1.0;
        double lp1State = 0.0;
        double lp2State = 0.0;
    };

    // --------------------------------------------------------------------------
    // Exact AB763 Dry Reverb-Mix Network: (3.3M // 10pF) -> (220k // 130pF V4B Miller)
    //   Zero: 4823 Hz, Pole: 5512 Hz => gentle +1.16 dB HF compensation shelf
    // --------------------------------------------------------------------------
    class DryReverbShimmer
    {
    public:
        void prepare(double osSampleRate) noexcept
        {
            constexpr double rDry       = 3.3e6;
            constexpr double cDry       = 10.0e-12;
            constexpr double rMix       = 220.0e3;
            constexpr double cMillerV4B = 130.0e-12; // V4B 12AX7A Miller (~115pF) + stray (~15pF)
            constexpr double rPar       = (rDry * rMix) / (rDry + rMix);
            constexpr double fZero      = 1.0 / (2.0 * kPi * rDry * cDry);
            constexpr double fPole      = 1.0 / (2.0 * kPi * rPar * (cDry + cMillerV4B));
            shelfBoost = (fPole / fZero) - 1.0; // Exact +0.1429 (+1.16 dB)

            const double kDry = std::tan(std::min(kPi * fPole / std::max(8000.0, osSampleRate), 1.45));
            dryShelfG = kDry / (1.0 + kDry);
            reset();
        }

        void reset() noexcept    { dryLpState = 0.0; }
        void sanitize() noexcept { dryLpState = flushDenormal(dryLpState); }

        inline double processSample(double dryIn) noexcept
        {
            const double vDry = (dryIn - dryLpState) * dryShelfG;
            const double dLp  = vDry + dryLpState;
            dryLpState = dLp + vDry;
            return dryIn + (dryIn - dLp) * shelfBoost;
        }

    private:
        double dryShelfG  = 0.08;
        double shelfBoost = 0.1429;
        double dryLpState = 0.0;
    };

    // --------------------------------------------------------------------------
    // Authentic 1x Base-Rate 64-Stage Dispersive Long-Tank 4AB3C1B Spring Reverb
    // v9.4.2: Monotonic H2 driver + 80 Hz AC-coupling HPF + 120 Hz output HPF
    // --------------------------------------------------------------------------
    class DispersiveSpringReverb1x
    {
    public:
        static constexpr size_t kDispStages = 32;

        void prepare(double baseFs)
        {
            fs = std::max(8000.0, baseFs);

            const double kHp = std::tan(std::min(kPi * 190.0 / fs, 1.45));
            preHpG = kHp / (1.0 + kHp);
            const double kLpIn = std::tan(std::min(kPi * 4600.0 / fs, 1.45));
            preLpG = kLpIn / (1.0 + kLpIn);

            const double kDrvHp = std::tan(std::min(kPi * 80.0 / fs, 1.45));
            drvDcHpG = kDrvHp / (1.0 + kDrvHp);

            const double kOutHp = std::tan(std::min(kPi * 120.0 / fs, 1.45));
            outDcHpG = kOutHp / (1.0 + kOutHp);

            const double kLpStock = std::tan(std::min(kPi * 3800.0 / fs, 1.45));
            const double kLpMod   = std::tan(std::min(kPi * 4100.0 / fs, 1.45));
            outLpGStock = kLpStock / (1.0 + kLpStock);
            outLpGMod   = kLpMod   / (1.0 + kLpMod);

            calcDripBell(2650.0, 1.9, 1.8);

            // --- 여기 추가 ---
            auto calcDispCoeff = [this](double coeffAt48k) noexcept -> float
            {
                const double k48 = (1.0 - coeffAt48k) / (1.0 + coeffAt48k);
                const double fc  = (48000.0 / kPi) * std::atan(k48);
                const double k   = std::tan(std::min(kPi * fc / fs, 1.45));
                return static_cast<float>(std::clamp((1.0 - k) / (1.0 + k), 0.05, 0.96));
            };
            dispCoeffA = calcDispCoeff(0.67);
            dispCoeffB = calcDispCoeff(0.72);

            const double srRatio = 48000.0 / fs;
            dampPoleA    = static_cast<float>(std::pow(0.22, srRatio));
            dampPoleB    = static_cast<float>(std::pow(0.25, srRatio));
            dampPoleBody = static_cast<float>(std::pow(0.28, srRatio));
            // -----------------

            const std::array<double, 4> delayMs { 34.4, 42.1, 29.3, 50.8 };
            for (size_t i = 0; i < 4; ++i)
            {
                const size_t len = std::max<size_t>(32, static_cast<size_t>(std::round(delayMs[i] * 0.001 * fs)));
                delayBuf[i].assign(len, 0.0f);
                delayIdx[i] = 0;
                dampLP[i] = 0.0f;
            }

            mixSmoothAlpha = timeConstantToAlpha(0.015, fs);
            reset();
        }

        void reset() noexcept
        {
            for (auto& b : delayBuf) std::fill(b.begin(), b.end(), 0.0f);
            dampLP.fill(0.0f);
            dispStateA.fill(0.0f);
            dispStateB.fill(0.0f);
            preHpState = preLpState = drvDcHpState = outLpState = outDcHpState = 0.0;
            dripZ1 = dripZ2 = 0.0;
            driverSat.reset();
            v4aRecoverySat.reset();
            tankActive = false;
        }

        void sanitize() noexcept
        {
            preHpState   = flushDenormal(preHpState);
            preLpState   = flushDenormal(preLpState);
            drvDcHpState = flushDenormal(drvDcHpState);
            outLpState   = flushDenormal(outLpState);
            outDcHpState = flushDenormal(outDcHpState);
            dripZ1       = flushDenormal(dripZ1);
            dripZ2       = flushDenormal(dripZ2);
            for (auto& v : dampLP)     v = flushDenormalF(v);
            for (auto& v : dispStateA) v = flushDenormalF(v);
            for (auto& v : dispStateB) v = flushDenormalF(v);
        }

        void setTargetMix(double targetMix, bool snap = false) noexcept
        {
            mixTarget = std::clamp(targetMix, 0.0, 1.0);
            if (snap)
                mixCurrent = mixTarget;
        }

        bool isIdle() const noexcept
        {
            return !tankActive && mixCurrent < 1.0e-5 && mixTarget < 1.0e-5;
        }

        inline double processWetOnly(double sendIn, bool crossfireMod,
                                     double b3Rail, double invB3Rail,
                                     const AdaaTanhLUT::Entry* lut) noexcept
        {
            mixCurrent += mixSmoothAlpha * (mixTarget - mixCurrent);
            if (mixCurrent <= 1.0e-5 || delayBuf[0].empty())
            {
                if (tankActive)
                    reset();
                return 0.0;
            }

            tankActive = true;
            if (!std::isfinite(sendIn))
                sendIn = 0.0;

            const double vHp = (sendIn - preHpState) * preHpG;
            const double hpLp = vHp + preHpState;
            preHpState = hpLp + vHp;
            const double hpOut = sendIn - hpLp;

            const double vLp = (hpOut - preLpState) * preLpG;
            const double filt = vLp + preLpState;
            preLpState = filt + vLp;

            // Pure ADAA-1 asymmetric reverb driver saturation (eliminates 1x non-ADAA aliasing)
            constexpr double kDrvBias = 0.08;
            const double drvBiasOff   = AdaaTanhLUT::evalTanh(kDrvBias, lut);
            const double drvIn        = filt * 1.45 * invB3Rail;
            const double driveRaw     = b3Rail * (driverSat.process(drvIn + kDrvBias, lut) - drvBiasOff) * 0.76;

            // 80 Hz reverb transformer AC coupling (blocks DC amplification in feedback tank)
            const double vDrvDc  = (driveRaw - drvDcHpState) * drvDcHpG;
            const double drvDcLp = vDrvDc + drvDcHpState;
            drvDcHpState = drvDcLp + vDrvDc;
            const float drive = static_cast<float>(driveRaw - drvDcLp);

            float springA = drive + dampLP[0] * 0.875f;
            const float coeffA = dispCoeffA;
            for (size_t s = 0; s < kDispStages; ++s)
            {
                const float z = dispStateA[s];
                const float w = springA + coeffA * z;
                springA = z - coeffA * w;
                dispStateA[s] = w;
            }
            const float outA = delayBuf[0][delayIdx[0]];
            delayBuf[0][delayIdx[0]] = springA;
            if (++delayIdx[0] >= delayBuf[0].size()) delayIdx[0] = 0;
            dampLP[0] = outA * (1.0f - dampPoleA) + dampLP[0] * dampPoleA;

            float springB = drive * 0.94f + dampLP[1] * 0.888f;
            const float coeffB = dispCoeffB;
            for (size_t s = 0; s < kDispStages; ++s)
            {
                const float z = dispStateB[s];
                const float w = springB + coeffB * z;
                springB = z - coeffB * w;
                dispStateB[s] = w;
            }
            const float outB = delayBuf[1][delayIdx[1]];
            delayBuf[1][delayIdx[1]] = springB;
            if (++delayIdx[1] >= delayBuf[1].size()) delayIdx[1] = 0;
            dampLP[1] = outB * (1.0f - dampPoleB) + dampLP[1] * dampPoleB;

            float bodySum = 0.0f;
            const float bodyAlpha = 1.0f - dampPoleBody;
            for (size_t i = 2; i < 4; ++i)
            {
                auto& buf = delayBuf[i];
                size_t& idx = delayIdx[i];
                const float delayed = buf[idx];
                dampLP[i] = delayed * bodyAlpha + dampLP[i] * dampPoleBody;
                buf[idx] = (outA + outB) * 0.22f + dampLP[i] * 0.82f;
                if (++idx >= buf.size()) idx = 0;
                bodySum += delayed;
            }

            const double tankRaw = static_cast<double>(outA * 0.44f + outB * 0.40f + bodySum * 0.16f);

            const double dripOut = dripB0 * tankRaw + dripZ1;
            dripZ1 = dripB1 * tankRaw - dripA1 * dripOut + dripZ2;
            dripZ2 = dripB2 * tankRaw - dripA2 * dripOut;

            const double outG = crossfireMod ? outLpGMod : outLpGStock;
            const double vOut = (dripOut - outLpState) * outG;
            const double lpOut = vOut + outLpState;
            outLpState = lpOut + vOut;

            // 120 Hz recovery coupling cap HPF (final DC & sub-mud guard)
            const double vOutDc  = (lpOut - outDcHpState) * outDcHpG;
            const double outDcLp = vOutDc + outDcHpState;
            outDcHpState = outDcLp + vOutDc;
            const double recIn = lpOut - outDcLp;

            // Pure ADAA-1 V4A (12AX7) asymmetric reverb recovery bloom (eliminates 1x non-ADAA aliasing)
            constexpr double kV4aBias = 0.10;
            const double v4aBiasOff   = AdaaTanhLUT::evalTanh(kV4aBias, lut);
            const double v4aU         = recIn * 1.35 * invB3Rail;
            const double wetOut       = b3Rail * (v4aRecoverySat.process(v4aU + kV4aBias, lut) - v4aBiasOff) * (1.0 / 1.35);

            return wetOut * mixCurrent * 1.45;
        }

    private:
        void calcDripBell(double fc, double Q, double gainDB) noexcept
        {
            const double A = std::pow(10.0, gainDB / 40.0);
            const double w0 = 2.0 * kPi * std::min(fc, fs * 0.44) / fs;
            const double alpha = std::sin(w0) / (2.0 * Q);
            const double cosW0 = std::cos(w0);
            const double invA0 = 1.0 / (1.0 + alpha / A);
            dripB0 = (1.0 + alpha * A) * invA0;
            dripB1 = (-2.0 * cosW0)    * invA0;
            dripB2 = (1.0 - alpha * A) * invA0;
            dripA1 = (-2.0 * cosW0)    * invA0;
            dripA2 = (1.0 - alpha / A) * invA0;
        }

        double fs = 48000.0;
        double mixCurrent = 0.0, mixTarget = 0.0, mixSmoothAlpha = 0.0014;
        double preHpG = 0.012, preHpState = 0.0;
        double preLpG = 0.23,  preLpState = 0.0;
        double drvDcHpG = 0.010, drvDcHpState = 0.0;
        double outLpGStock = 0.20, outLpGMod = 0.21, outLpState = 0.0;
        double outDcHpG = 0.015, outDcHpState = 0.0;
        double dripB0 = 1.0, dripB1 = 0.0, dripB2 = 0.0, dripA1 = 0.0, dripA2 = 0.0;
        double dripZ1 = 0.0, dripZ2 = 0.0;

        std::array<std::vector<float>, 4> delayBuf;
        std::array<size_t, 4> delayIdx { 0, 0, 0, 0 };
        std::array<float, 4>  dampLP { 0.0f, 0.0f, 0.0f, 0.0f };
        std::array<float, kDispStages> dispStateA {};
        std::array<float, kDispStages> dispStateB {};
        float dispCoeffA = 0.67f, dispCoeffB = 0.72f;
        float dampPoleA = 0.22f, dampPoleB = 0.25f, dampPoleBody = 0.28f;
        AdAaSymSat driverSat, v4aRecoverySat;
        bool tankActive = false;
    };

    // --------------------------------------------------------------------------
    // Organic Asymmetric Neon-Bulb + CdS LDR Optocoupler ("Roach") Tremolo
    // --------------------------------------------------------------------------
    class OptoTremolo
    {
    public:
        void prepare(double sampleRate)
        {
            fs = std::max(8000.0, sampleRate);
            ldrAtk = std::exp(-1.0 / (0.008 * fs));
            ldrRel = std::exp(-1.0 / (0.042 * fs));
            cachedHz = -1.0;
            reset();
            setSpeed(4.0);
        }

        void reset() noexcept
        {
            oscCos   = 1.0;
            oscSin   = 0.0;
            ldrState = 0.0;
            renormCounter = 0;
        }

        void sanitize() noexcept
        {
            ldrState = flushDenormal(ldrState);
        }

        void setSpeed(double speedHz) noexcept
        {
            if (speedHz != cachedHz)
            {
                cachedHz = speedHz;
                const double w = 2.0 * kPi * speedHz / fs;
                dCos = std::cos(w);
                dSin = std::sin(w);
            }
        }

        inline double processSample(double x, double intensity, bool crossfireMod) noexcept
        {
            if (crossfireMod)
            {
                ldrState *= ldrRel;
                return x * 1.09;
            }

            if (intensity <= 0.0005)
            {
                ldrState *= ldrRel;
                return x;
            }

            const double nextCos = oscCos * dCos - oscSin * dSin;
            const double nextSin = oscSin * dCos + oscCos * dSin;
            oscCos = nextCos;
            oscSin = nextSin;

            if ((++renormCounter & 1023u) == 0u)
            {
                const double invMag = 0.5 * (3.0 - (oscCos * oscCos + oscSin * oscSin));
                oscCos *= invMag;
                oscSin *= invMag;
            }

            const double lamp = std::clamp((oscSin + 0.15) / 1.15, 0.0, 1.0);
            const double bulb = lamp * lamp;
            const double c    = (bulb > ldrState) ? ldrAtk : ldrRel;
            ldrState = c * ldrState + (1.0 - c) * bulb;

            const double atten  = 1.0 / (1.0 + intensity * intensity * 3.8 * ldrState);
            const double makeup = 1.0 + intensity * 0.15;
            return x * atten * makeup;
        }

    private:
        double fs = 192000.0;
        double cachedHz = -1.0;
        double dCos = 1.0, dSin = 0.0;
        double oscCos = 1.0, oscSin = 0.0;
        double ldrAtk = 0.999, ldrRel = 0.9999, ldrState = 0.0;
        uint32_t renormCounter = 0;
    };

    // --------------------------------------------------------------------------
    // Ultra Physical '78 Silverface 70W Ultralinear Power Amp Stage (v9.4.1)
    //   - Tight Fixed-Bias Class-AB1 6L6GC Push-Pull (kAbOverlapSq = 0.032)
    //   - Calibrated 6L6GC headroom (ulScale 1.38/1.30, kneeT 0.16/0.10, drive 2.58/2.72)
    //     so power tubes compress & bark authentically without overly wide clean zone
    // --------------------------------------------------------------------------
    class PowerAmpStage
    {
    public:
        struct RailCache
        {
            double ltpPHeadroom, ltpNHeadroom;
            double invLtpP, invLtpN;
            double ltpBiasP, ltpBiasN;
            double pwrPlateScale, invPwrPlate;
            double screenDrive, pwrGridThresh;
            double otFluxScale, invOtFluxScale;
        };

        void prepare(double sampleRate)
        {
            fs = std::max(16000.0, sampleRate);

            const double kPiHp = std::tan(std::min(kPi * 58.0 / fs, 1.45));
            piGridHpG = kPiHp / (1.0 + kPiHp);

            // '68 40W Schumacher 022848 OT (38 Hz primary rolloff, 125 Hz core flux, 11.5 kHz paper-interleaved HF rolloff)
            const double kOtSub  = std::tan(std::min(kPi * 38.0    / fs, 1.45));
            const double kOtCore = std::tan(std::min(kPi * 125.0   / fs, 1.45));
            const double kOtHf   = std::tan(std::min(kPi * 11500.0 / fs, 1.45));
            const double kNfb    = std::tan(std::min(kPi * std::min(36000.0, fs * 0.35) / fs, 1.45));
            const double kDcOut  = std::tan(std::min(kPi * 8.0     / fs, 1.45));
            otSubHpG = kOtSub  / (1.0 + kOtSub);
            otCoreG  = kOtCore / (1.0 + kOtCore);
            otHfG    = kOtHf   / (1.0 + kOtHf);
            nfbLpG   = kNfb    / (1.0 + kNfb);
            outDcG   = kDcOut  / (1.0 + kDcOut);

            jaRelaxAlpha = 1.0 - std::exp(-1.0 / std::max(1.0, 0.000113 * fs));
            jaLeakCoeff  = std::exp(-1.0 / (0.065 * fs));

            // 6L6GC 1.5k grid stopper + 0.1uF / 220k (22ms) coupling-cap bias shift
            pwrGridChg  = 1.0 - std::exp(-1.0 / std::max(1.0, 0.002 * fs));
            pwrGridDis  = 1.0 - std::exp(-1.0 / std::max(1.0, 0.022 * fs));

            initialized = false;
            setConfiguration(false);
            reset();
        }

        void setConfiguration(bool crossfireMod) noexcept
        {
            if (!initialized || currentMod != crossfireMod)
            {
                initialized = true;
                currentMod  = crossfireMod;
                const double piHpFc = crossfireMod ? 34.0 : 28.0;
                const double kPiHp  = std::tan(std::min(kPi * piHpFc / fs, 1.45));
                piGridHpG = kPiHp / (1.0 + kPiHp);
                updateReactiveLoad(crossfireMod);
            }
        }

        void reset() noexcept
        {
            nfbState    = 0.0;
            nfbOut      = 0.0;
            piHpState   = 0.0;
            otSubState  = 0.0;
            otCoreState = 0.0;
            otHfState   = 0.0;
            outDcState  = 0.0;
            otPrevH     = 0.0;
            otMirr      = 0.0;
            pwrGridCapP = 0.0;
            pwrGridCapN = 0.0;
            ltpSatP.reset();
            ltpSatN.reset();
            tube6L6Pos.reset();
            tube6L6Neg.reset();
            otCoreSat.reset();
            for (int i = 0; i < 2; ++i)
                rlZ1[i] = rlZ2[i] = 0.0;
        }

        void sanitize() noexcept
        {
            nfbState    = flushDenormal(nfbState);
            nfbOut      = flushDenormal(nfbOut);
            piHpState   = flushDenormal(piHpState);
            otSubState  = flushDenormal(otSubState);
            otCoreState = flushDenormal(otCoreState);
            otHfState   = flushDenormal(otHfState);
            outDcState  = flushDenormal(outDcState);
            otPrevH     = flushDenormal(otPrevH);
            otMirr      = flushDenormal(otMirr);
            pwrGridCapP = flushDenormal(pwrGridCapP);
            pwrGridCapN = flushDenormal(pwrGridCapN);
            for (int i = 0; i < 2; ++i)
            {
                rlZ1[i] = flushDenormal(rlZ1[i]);
                rlZ2[i] = flushDenormal(rlZ2[i]);
            }
        }

        static inline RailCache makeRailCache(double b1, double b2, double b3, bool crossfireMod) noexcept
        {
            RailCache rc;
            const double piBase   = crossfireMod ? 1.42 : 1.46;
            // AB763 12AT7 LTP (82k / 100k 플레이트 저항에 의한 자연스러운 비대칭)
            const double mismatch = crossfireMod ? 0.015 : 0.035;
            rc.ltpPHeadroom   = piBase * (1.0 + mismatch) * b3;
            rc.ltpNHeadroom   = piBase * (1.0 - mismatch) * b3;
            rc.invLtpP        = 1.0 / rc.ltpPHeadroom;
            rc.invLtpN        = 1.0 / rc.ltpNHeadroom;
            rc.ltpBiasP       =  (crossfireMod ? 0.11 : 0.15) * b3;
            rc.ltpBiasN       = -(crossfireMod ? 0.11 : 0.15) * b3;

            const double ab763Scale = crossfireMod ? 1.24 : 1.16;
            const double nomRail    = crossfireMod ? 1.05 : 0.95;
            const double b2Norm     = std::clamp(b2 / nomRail, 0.70, 1.15);

            // B+1: 6L6GC 플레이트 최대 스윙 헤드룸 / B+2: 스크린 그리드 증폭(gm) 압축 분리
            rc.pwrPlateScale = ab763Scale * b1;
            rc.invPwrPlate   = 1.0 / std::max(0.55, rc.pwrPlateScale);
            rc.screenDrive   = 0.25 + 0.75 * b2Norm;
            rc.pwrGridThresh = (crossfireMod ? 0.88 : 0.82) * b2Norm;

            // 40W 022848 OT 철심 포화 민감도
            rc.otFluxScale    = (crossfireMod ? 0.52 : 0.58) / std::max(0.55, b1);
            rc.invOtFluxScale = 1.0 / rc.otFluxScale;
            return rc;
        }

        inline double processSample(double x, bool cabSimOn, const RailCache& rc,
                                    const AdaaTanhLUT::Entry* lut,
                                    double& currentAcc) noexcept
        {
            if (!std::isfinite(x))
                x = 0.0;

            // 1. PI Input Coupling HPF (22 Hz)
            const double vPi = (x - piHpState) * piGridHpG;
            const double piLp = vPi + piHpState;
            piHpState = piLp + vPi;
            const double piCoupled = x - piLp;

            // 2. Closed-Loop Global Negative Feedback ('68 AB763 2-ohm tap, 820R/100R 느슨한 댐핑)
            const double nfbBeta = currentMod ? 0.25 : 0.30;

            // 3. Differential 2-Branch 12AT7 Long-Tailed Pair PI (B+3 Coupled, ADAA-LUT)
            const double piDiff = piCoupled - nfbBeta * nfbOut;
            const double ltpOffP = AdaaTanhLUT::evalTanh(rc.ltpBiasP * rc.invLtpP, lut);
            const double ltpOffN = AdaaTanhLUT::evalTanh(rc.ltpBiasN * rc.invLtpN, lut);
            const double ltpP = rc.ltpPHeadroom * (ltpSatP.process(( piDiff + rc.ltpBiasP) * rc.invLtpP, lut) - ltpOffP);
            const double ltpN = rc.ltpNHeadroom * (ltpSatN.process((-piDiff + rc.ltpBiasN) * rc.invLtpN, lut) - ltpOffN);
            const double piOut = 0.5 * (ltpP - ltpN);

            // 4. '68 AB763 Fixed-Bias Class-AB1/AB2 Dual 6L6GC Push-Pull (40W)
            //    B+2 스크린 압축(screenDrive) + 1.5k/0.1uF 그리드 전도 및 바이어스 시프트
            const double openLoopDrive = (currentMod ? 4.25 : 4.00) * rc.screenDrive;
            const double sc            = (piOut * openLoopDrive) * rc.invPwrPlate;

            const double kneeT    = currentMod ? 0.12 : 0.14;
            const double kPosGain = currentMod ? 1.018 : 1.012;
            const double kNegGain = currentMod ? 0.982 : 0.988;

            constexpr double kAbOverlapSq = 0.038;
            constexpr double kIdleHalf    = 0.0974679434; // 0.5 * sqrt(0.038)
            const double kBiasDc = AdaaLinearKnee::eval(kIdleHalf * kPosGain, kneeT, lut)
                                 - AdaaLinearKnee::eval(kIdleHalf * kNegGain, kneeT, lut);

            const double vP =  sc - pwrGridCapP;
            const double vN = -sc - pwrGridCapN;
            const double sPosRaw = 0.5 * (vP + std::sqrt(vP * vP + kAbOverlapSq));
            const double sNegRaw = 0.5 * (vN + std::sqrt(vN * vN + kAbOverlapSq));

            // Analytical ZDF 6L6GC Forward Grid Conduction (k = 0.85, eps = 0.012)
            constexpr double kPwrC1   = 0.77027027;
            constexpr double kPwrC2   = 0.22972973;
            constexpr double kPwrKEps = 0.0222;
            const double vth    = rc.pwrGridThresh;
            const double vgZero = kPwrC2 * (std::sqrt(vth * vth + kPwrKEps) - vth);

            const double uP    = sPosRaw - vth;
            const double vgPos = std::max(0.0, vth + kPwrC1 * uP - kPwrC2 * std::sqrt(uP * uP + kPwrKEps) + vgZero);
            const double uN    = sNegRaw - vth;
            const double vgNeg = std::max(0.0, vth + kPwrC1 * uN - kPwrC2 * std::sqrt(uN * uN + kPwrKEps) + vgZero);

            const double igP = (sPosRaw > vgPos) ? (sPosRaw - vgPos) : 0.0;
            const double igN = (sNegRaw > vgNeg) ? (sNegRaw - vgNeg) : 0.0;
            pwrGridCapP = std::clamp(pwrGridCapP + (pwrGridChg * 0.55) * igP - pwrGridDis * pwrGridCapP, 0.0, 0.20);
            pwrGridCapN = std::clamp(pwrGridCapN + (pwrGridChg * 0.55) * igN - pwrGridDis * pwrGridCapN, 0.0, 0.20);

            const double posBranch   = tube6L6Pos.process(vgPos * kPosGain, kneeT, lut);
            const double negBranch   = tube6L6Neg.process(vgNeg * kNegGain, kneeT, lut);
            const double powerOutRaw = (posBranch - negBranch - kBiasDc) * rc.pwrPlateScale;

            // Accumulate 6L6GC power current demand for 1x Multi-Stage B+1..B+4 Ladder
            currentAcc += std::abs(powerOutRaw);

            // 5. 70W Schumacher 013691 OT: Primary HPF + Unity-Calibrated Jiles-Atherton Hysteresis + HF Leak
            const double vSub = (powerOutRaw - otSubState) * otSubHpG;
            const double subLp = vSub + otSubState;
            otSubState = subLp + vSub;
            const double otAc = powerOutRaw - subLp;

            const double vCore = (otAc - otCoreState) * otCoreG;
            const double otFluxLow = vCore + otCoreState;
            otCoreState = otFluxLow + vCore;
            const double otFluxHigh = otAc - otFluxLow;

            const double H  = otFluxLow * rc.otFluxScale;
            const double dH = H - otPrevH;
            otPrevH = H;

            const double mAn = otCoreSat.process(0.84 * H + 0.16 * otMirr, lut);
            const double dir     = (dH >= 0.0) ? 1.0 : -1.0;
            const double deltaM  = mAn - otMirr;
            const double pinStep = std::min(0.85, std::abs(dH) * 6.5 + jaRelaxAlpha);
            const double dmIrr   = (dir * deltaM > 0.0) ? (deltaM * pinStep) : (deltaM * 0.08 * pinStep);
            otMirr = std::clamp((otMirr + dmIrr) * jaLeakCoeff, -1.35, 1.35);

            const double otWarmLow = (0.72 * mAn + 0.28 * otMirr) * rc.invOtFluxScale;
            const double otCoreOut = otWarmLow + otFluxHigh;

            const double vHf = (otCoreOut - otHfState) * otHfG;
            const double powerOut = vHf + otHfState;
            otHfState = powerOut + vHf;

            // 6. Reactive 4x10" CTS Speaker Impedance Load (remains active in DI mode too!)
            double loadedOut = powerOut;
            for (int i = 0; i < 2; ++i)
            {
                const double y = rlB0[i] * loadedOut + rlZ1[i];
                rlZ1[i] = rlB1[i] * loadedOut - rlA1[i] * y + rlZ2[i];
                rlZ2[i] = rlB2[i] * loadedOut - rlA2[i] * y;
                loadedOut = y;
            }

            // 7. Update TPT-damped Global NFB state
            const double vNfb = (loadedOut - nfbState) * nfbLpG;
            const double nfbNext = vNfb + nfbState;
            nfbState = nfbNext + vNfb;
            nfbOut   = nfbNext;

            // 8. 8 Hz Output DC Blocker + Stock<->Mod loudness match
            const double vDcOut = (loadedOut - outDcState) * outDcG;
            const double dcLp   = vDcOut + outDcState;
            outDcState = dcLp + vDcOut;
            const double out = (loadedOut - dcLp) * modLevelMatch;

            (void)cabSimOn;
            return out;
        }

    private:
        void updateReactiveLoad(bool crossfireMod) noexcept
        {
            const double resGainDb = crossfireMod ? 2.00 : 2.25;
            const double indGainDb = crossfireMod ? 2.20 : 2.00;

            modLevelMatch = crossfireMod ? 0.76 : 0.86;

            // 4x10" CTS mechanical resonance (95 Hz) + true voice-coil inductance high-shelf (2.4 kHz, damped by NFB)
            calcRlPeaking  (0, 95.0,   1.85, resGainDb);
            calcRlHighShelf(1, 2400.0, 0.65, indGainDb);
        }

        void calcRlHighShelf(int idx, double fc, double Q, double gainDB) noexcept
        {
            if (fc >= fs * 0.45)
            {
                rlB0[idx] = 1.0;
                rlB1[idx] = rlB2[idx] = rlA1[idx] = rlA2[idx] = 0.0;
                return;
            }
            const double A = std::pow(10.0, gainDB / 40.0);
            const double w0 = 2.0 * kPi * fc / fs;
            const double cosW0 = std::cos(w0);
            const double sinW0 = std::sin(w0);
            const double alpha = sinW0 / (2.0 * std::max(0.15, Q));
            const double twoSqrtAAlpha = 2.0 * std::sqrt(A) * alpha;

            const double nb0 = A * ((A + 1.0) + (A - 1.0) * cosW0 + twoSqrtAAlpha);
            const double nb1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cosW0);
            const double nb2 = A * ((A + 1.0) + (A - 1.0) * cosW0 - twoSqrtAAlpha);
            const double na0 = (A + 1.0) - (A - 1.0) * cosW0 + twoSqrtAAlpha;
            const double na1 = 2.0 * ((A - 1.0) - (A + 1.0) * cosW0);
            const double na2 = (A + 1.0) - (A - 1.0) * cosW0 - twoSqrtAAlpha;
            const double invA0 = 1.0 / na0;

            rlB0[idx] = nb0 * invA0;
            rlB1[idx] = nb1 * invA0;
            rlB2[idx] = nb2 * invA0;
            rlA1[idx] = na1 * invA0;
            rlA2[idx] = na2 * invA0;
        }

        void calcRlPeaking(int idx, double fc, double Q, double gainDB) noexcept
        {
            if (fc >= fs * 0.45)
            {
                rlB0[idx] = 1.0;
                rlB1[idx] = rlB2[idx] = rlA1[idx] = rlA2[idx] = 0.0;
                return;
            }

            const double A = std::pow(10.0, gainDB / 40.0);
            const double w0 = 2.0 * kPi * fc / fs;
            const double alpha = std::sin(w0) / (2.0 * Q);
            const double cosW0 = std::cos(w0);

            const double nb0 = 1.0 + alpha * A;
            const double nb1 = -2.0 * cosW0;
            const double nb2 = 1.0 - alpha * A;
            const double invNa0 = 1.0 / (1.0 + alpha / A);
            const double na1 = -2.0 * cosW0;
            const double na2 = 1.0 - alpha / A;

            rlB0[idx] = nb0 * invNa0;
            rlB1[idx] = nb1 * invNa0;
            rlB2[idx] = nb2 * invNa0;
            rlA1[idx] = na1 * invNa0;
            rlA2[idx] = na2 * invNa0;
        }

        double fs = 192000.0;
        double jaRelaxAlpha = 0.045;
        double jaLeakCoeff = 0.9999;
        bool currentMod = false;
        bool initialized = false;
        double modLevelMatch = 1.0;

        double piGridHpG = 0.00036;
        double piHpState = 0.0;

        double otSubHpG = 0.00042, otSubState = 0.0;
        double otCoreG  = 0.0017,  otCoreState = 0.0;
        double otHfG    = 0.18,    otHfState = 0.0;
        double nfbLpG   = 0.21,    nfbState = 0.0, nfbOut = 0.0;
        double outDcG   = 0.00013, outDcState = 0.0;
        double otPrevH  = 0.0,     otMirr = 0.0;
        double pwrGridChg = 0.0004, pwrGridDis = 0.00024;
        double pwrGridCapP = 0.0,  pwrGridCapN = 0.0;

        AdAaSymSat     ltpSatP;
        AdAaSymSat     ltpSatN;
        AdaaLinearKnee tube6L6Pos;
        AdaaLinearKnee tube6L6Neg;
        AdAaSymSat     otCoreSat;

        double rlB0[2] = { 1.0, 1.0 }, rlB1[2] = { 0.0, 0.0 }, rlB2[2] = { 0.0, 0.0 };
        double rlA1[2] = { 0.0, 0.0 }, rlA2[2] = { 0.0, 0.0 };
        double rlZ1[2] = { 0.0, 0.0 }, rlZ2[2] = { 0.0, 0.0 };
    };

    // --------------------------------------------------------------------------
    // Dynamic 4x10" CTS Open-Back Cabinet & Console Mic Preamp (1x Rate)
    // v9.4.2: kReflBufSize = 2048 for 192 kHz + monotonic H2 cone/iron waveshaping
    // --------------------------------------------------------------------------
    class DynamicSpeakerStage
    {
    public:
        static constexpr int    kNumBiquads  = 11;
        static constexpr size_t kReflBufSize = 2048;
        static constexpr size_t kReflMask    = kReflBufSize - 1;

        void prepare(double sampleRate)
        {
            fs = std::max(8000.0, sampleRate);

            thermAtk = 1.0 - std::exp(-1.0 / std::max(1.0, 0.120 * fs));
            thermRel = 1.0 - std::exp(-1.0 / std::max(1.0, 0.900 * fs));

            const double kDuf = std::tan(std::min(kPi * 115.0 / fs, 1.45));
            duffingG = kDuf / (1.0 + kDuf);

            const double kDc = std::tan(std::min(kPi * 20.0 / fs, 1.45));
            diDcGuardG = kDc / (1.0 + kDc);

            // Authentic 10" CTS paper-cone breakup band (1.4 - 2.8 kHz, woody rather than fizzy)
            const double kMidHi = std::tan(std::min(kPi * std::min(2800.0, fs * 0.40) / fs, 1.45));
            const double kMidLo = std::tan(std::min(kPi * std::min(1400.0, fs * 0.35) / fs, 1.45));
            coneMidLpG = kMidHi / (1.0 + kMidHi);
            coneMidHpG = kMidLo / (1.0 + kMidLo);

            const double kLeHi = std::tan(std::min(kPi * std::min(12000.0, fs * 0.43) / fs, 1.45));
            const double kLeLo = std::tan(std::min(kPi * std::min(8200.0,  fs * 0.40) / fs, 1.45));
            leGOpen   = kLeHi / (1.0 + kLeHi);
            leGClosed = kLeLo / (1.0 + kLeLo);
            excAtk = 1.0 - std::exp(-1.0 / std::max(1.0, 0.010 * fs));
            excRel = 1.0 - std::exp(-1.0 / std::max(1.0, 0.080 * fs));

            const std::array<double, 6> tapMs { 0.42, 0.88, 1.44, 2.18, 4.15, 6.45 };
            for (size_t i = 0; i < 6; ++i)
                reflTaps[i] = std::clamp(tapMs[i] * 0.001 * fs, 1.0, static_cast<double>(kReflBufSize - 2));
            const double kReflLp = std::tan(std::min(kPi * 2600.0 / fs, 1.45));
            reflLpG = kReflLp / (1.0 + kReflLp);

            const double kIron = std::tan(std::min(kPi * 95.0 / fs, 1.45));
            ironLpG = kIron / (1.0 + kIron);
            const double kPostDc = std::tan(std::min(kPi * 8.0 / fs, 1.45));
            postDcG = kPostDc / (1.0 + kPostDc);

            // Authentic 4x10" CTS Open-Back Super Reverb voicing (woody body + smooth paper-cone HF rolloff)
            calcHighPass(0, 78.0,   0.68);
            calcPeaking (1, 115.0,  1.20,  +0.50);
            calcPeaking (2, 340.0,  1.15,  -1.15);
            calcPeaking (3, 950.0,  1.10,  +0.75);
            calcPeaking (4, 2150.0, 1.35,  +0.45);
            calcLowPass (5, 4600.0, 0.68);

            calcHighPass (6, 48.0,    0.7071);
            calcPeaking  (7, 280.0,   1.20, -0.35);
            calcLowPass  (8, 5800.0,  0.7071);
            calcPeaking  (9, 115.0,   0.85,  0.00);
            calcPeaking  (10, 5800.0, 2.40, -2.50);


            reset();
        }

        void reset() noexcept
        {
            thermalEnv   = 0.0;
            duffingState = 0.0;
            diDcState    = 0.0;
            excursionEnv = 0.0;
            coneMidLpSt  = 0.0;
            coneMidHpSt  = 0.0;
            prevMidBand  = 0.0;
            leState      = 0.0;
            reflLpState  = 0.0;
            reflWriteIdx = 0;
            reflBuf.fill(0.0);
            ironLpState  = 0.0;
            postDcState  = 0.0;
            coneMidSat.reset();
            ironSat.reset();
            for (int i = 0; i < kNumBiquads; ++i)
                z1[i] = z2[i] = 0.0;
        }

        void sanitize() noexcept
        {
            thermalEnv   = flushDenormal(thermalEnv);
            duffingState = flushDenormal(duffingState);
            diDcState    = flushDenormal(diDcState);
            excursionEnv = flushDenormal(excursionEnv);
            coneMidLpSt  = flushDenormal(coneMidLpSt);
            coneMidHpSt  = flushDenormal(coneMidHpSt);
            prevMidBand  = flushDenormal(prevMidBand);
            leState      = flushDenormal(leState);
            reflLpState  = flushDenormal(reflLpState);
            ironLpState  = flushDenormal(ironLpState);
            postDcState  = flushDenormal(postDcState);
            for (int i = 0; i < kNumBiquads; ++i)
            {
                z1[i] = flushDenormal(z1[i]);
                z2[i] = flushDenormal(z2[i]);
            }
        }

        inline double processCabSim(double x, bool crossfireMod) noexcept
        {
            if (!std::isfinite(x)) return 0.0;
            const double thermDepth   = crossfireMod ? 0.065 : 0.095;
            const double duffingDepth = crossfireMod ? 0.025 : 0.040;

            const double pwr = std::min(2.0, x * x);
            thermalEnv += ((pwr > thermalEnv) ? thermAtk : thermRel) * (pwr - thermalEnv);
            const double s = x / (1.0 + thermDepth * thermalEnv);

            const double vDuf = (s - duffingState) * duffingG;
            const double lowBand = vDuf + duffingState;
            duffingState = lowBand + vDuf;
            const double highBand = s - lowBand;
            const double lb2 = lowBand * lowBand;
            const double lowSat = lowBand - duffingDepth * lowBand * lb2 / (1.0 + 0.6 * lb2);
            double mech = highBand + lowSat;

            const double vMl = (mech - coneMidLpSt) * coneMidLpG;
            const double ml  = vMl + coneMidLpSt;
            coneMidLpSt = ml + vMl;
            const double vMh = (ml - coneMidHpSt) * coneMidHpG;
            const double mh  = vMh + coneMidHpSt;
            coneMidHpSt = mh + vMh;
            const double midBand = ml - mh;

            // Pure ADAA-1 asymmetric cone breakup (0.5-sample delay-aligned subtraction)
            const auto* lut = AdaaTanhLUT::getTable();
            constexpr double kConeBias = 0.18;
            constexpr double kConeNorm = 1.0 / (1.05 * 0.968287);
            const double coneBiasOff   = AdaaTanhLUT::evalTanh(kConeBias, lut);
            const double midRef        = 0.5 * (midBand + prevMidBand);
            prevMidBand                = midBand;
            const double midDrv        = midBand * 1.05;
            const double midHarm       = (coneMidSat.process(midDrv + kConeBias, lut) - coneBiasOff) * kConeNorm - midRef;
            mech += midHarm * (crossfireMod ? 0.09 : 0.12);

            const double absX = std::abs(mech);
            excursionEnv += ((absX > excursionEnv) ? excAtk : excRel) * (absX - excursionEnv);
            const double leMod = std::clamp(excursionEnv * 0.22, 0.0, 1.0);
            const double leG   = leGOpen + leMod * (leGClosed - leGOpen);
            const double vLe   = (mech - leState) * leG;
            double spk = vLe + leState;
            leState = spk + vLe;

            for (int i = 0; i < 6; ++i)
            {
                const double y = b0[i] * spk + z1[i];
                z1[i] = b1[i] * spk - a1[i] * y + z2[i];
                z2[i] = b2[i] * spk - a2[i] * y;
                spk = y;
            }

            reflBuf[reflWriteIdx] = spk;
            auto readTap = [this](double dSamp) noexcept
            {
                const size_t dInt = static_cast<size_t>(dSamp);
                const double frac = dSamp - static_cast<double>(dInt);
                const size_t i0 = (reflWriteIdx - dInt) & kReflMask;
                const size_t i1 = (i0 - 1u) & kReflMask;
                return reflBuf[i0] + frac * (reflBuf[i1] - reflBuf[i0]);
            };
            const double t0 = readTap(reflTaps[0]);
            const double t1 = readTap(reflTaps[1]);
            const double t2 = readTap(reflTaps[2]);
            const double t3 = readTap(reflTaps[3]);
            const double t4 = readTap(reflTaps[4]);
            const double t5 = readTap(reflTaps[5]);
            reflWriteIdx = (reflWriteIdx + 1u) & kReflMask;

            const double rawRefl = t1 * 0.060 - t2 * 0.038 + t3 * 0.035 + t4 * 0.040 - t5 * 0.025;
            const double vRefl = (rawRefl - reflLpState) * reflLpG;
            const double filtRefl = vRefl + reflLpState;
            reflLpState = filtRefl + vRefl;

            double cabSig = (spk - t0 * 0.035 + filtRefl) * 0.96;

            for (int i = 6; i < 9; ++i)
            {
                const double y = b0[i] * cabSig + z1[i];
                z1[i] = b1[i] * cabSig - a1[i] * y + z2[i];
                z2[i] = b2[i] * cabSig - a2[i] * y;
                cabSig = y;
            }

            const double vIr = (cabSig - ironLpState) * ironLpG;
            const double ironLow = vIr + ironLpState;
            ironLpState = ironLow + vIr;
            const double ironHigh = cabSig - ironLow;

            // Pure ADAA-1 asymmetric console iron transformer saturation
            // Pure ADAA-1 subtle studio console transformer headroom
            constexpr double kIronHead = 5.0;
            constexpr double kIronBias = 0.03;
            constexpr double kIronNorm = 1.000900;
            const double ironBiasOff   = AdaaTanhLUT::evalTanh(kIronBias, lut);
            const double iu            = ironLow / kIronHead;
            double cOut = (kIronHead * kIronNorm) * (ironSat.process(iu + kIronBias, lut) - ironBiasOff) + ironHigh;

            for (int i = 9; i < kNumBiquads; ++i)
            {
                const double y = b0[i] * cOut + z1[i];
                z1[i] = b1[i] * cOut - a1[i] * y + z2[i];
                z2[i] = b2[i] * cOut - a2[i] * y;
                cOut = y;
            }

            const double vDc = (cOut - postDcState) * postDcG;
            const double dcLp = vDc + postDcState;
            postDcState = dcLp + vDc;
            return cOut - dcLp;
        }

        inline double processDiGuard(double x) noexcept
        {
            if (!std::isfinite(x)) return 0.0;
            const double v = (x - diDcState) * diDcGuardG;
            const double lp = v + diDcState;
            diDcState = lp + v;
            return x - lp;
        }

    private:
        void calcPeaking(int idx, double fc, double Q, double gainDB) noexcept
        {
            if (fc >= fs * 0.46)
            {
                b0[idx] = 1.0; b1[idx] = b2[idx] = a1[idx] = a2[idx] = 0.0;
                return;
            }
            const double A = std::pow(10.0, gainDB / 40.0);
            const double w0 = 2.0 * kPi * fc / fs;
            const double alpha = std::sin(w0) / (2.0 * Q);
            const double cosW0 = std::cos(w0);
            const double invNa0 = 1.0 / (1.0 + alpha / A);
            b0[idx] = (1.0 + alpha * A) * invNa0;
            b1[idx] = (-2.0 * cosW0)    * invNa0;
            b2[idx] = (1.0 - alpha * A) * invNa0;
            a1[idx] = (-2.0 * cosW0)    * invNa0;
            a2[idx] = (1.0 - alpha / A) * invNa0;
        }

        void calcLowPass(int idx, double fc, double Q) noexcept
        {
            const double safeFc = std::min(fc, fs * 0.45);
            const double w0 = 2.0 * kPi * safeFc / fs;
            const double alpha = std::sin(w0) / (2.0 * Q);
            const double cosW0 = std::cos(w0);
            const double invNa0 = 1.0 / (1.0 + alpha);
            b0[idx] = ((1.0 - cosW0) * 0.5) * invNa0;
            b1[idx] = (1.0 - cosW0)         * invNa0;
            b2[idx] = ((1.0 - cosW0) * 0.5) * invNa0;
            a1[idx] = (-2.0 * cosW0)        * invNa0;
            a2[idx] = (1.0 - alpha)         * invNa0;
        }

        void calcHighPass(int idx, double fc, double Q) noexcept
        {
            const double safeFc = std::min(fc, fs * 0.45);
            const double w0 = 2.0 * kPi * safeFc / fs;
            const double alpha = std::sin(w0) / (2.0 * Q);
            const double cosW0 = std::cos(w0);
            const double invNa0 = 1.0 / (1.0 + alpha);
            b0[idx] = ((1.0 + cosW0) * 0.5)  * invNa0;
            b1[idx] = (-(1.0 + cosW0))       * invNa0;
            b2[idx] = ((1.0 + cosW0) * 0.5)  * invNa0;
            a1[idx] = (-2.0 * cosW0)         * invNa0;
            a2[idx] = (1.0 - alpha)          * invNa0;
        }

        void calcHighShelf(int idx, double fc, double Q, double gainDB) noexcept
        {
            if (fc >= fs * 0.45)
            {
                b0[idx] = 1.0; b1[idx] = b2[idx] = a1[idx] = a2[idx] = 0.0;
                return;
            }
            const double A = std::pow(10.0, gainDB / 40.0);
            const double w0 = 2.0 * kPi * fc / fs;
            const double cosW0 = std::cos(w0);
            const double sinW0 = std::sin(w0);
            const double alpha = sinW0 / (2.0 * std::max(0.15, Q));
            const double twoSqrtAAlpha = 2.0 * std::sqrt(A) * alpha;

            const double nb0 = A * ((A + 1.0) + (A - 1.0) * cosW0 + twoSqrtAAlpha);
            const double nb1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cosW0);
            const double nb2 = A * ((A + 1.0) + (A - 1.0) * cosW0 - twoSqrtAAlpha);
            const double na0 = (A + 1.0) - (A - 1.0) * cosW0 + twoSqrtAAlpha;
            const double na1 = 2.0 * ((A - 1.0) - (A + 1.0) * cosW0);
            const double na2 = (A + 1.0) - (A - 1.0) * cosW0 - twoSqrtAAlpha;
            const double invA0 = 1.0 / na0;
            b0[idx] = nb0 * invA0; b1[idx] = nb1 * invA0; b2[idx] = nb2 * invA0;
            a1[idx] = na1 * invA0; a2[idx] = na2 * invA0;
        }

        double fs = 48000.0;
        double thermalEnv = 0.0;
        double thermAtk = 0.00017, thermRel = 0.000023;
        double duffingG = 0.01, duffingState = 0.0;
        double diDcGuardG = 0.0013, diDcState = 0.0;

        double coneMidLpG = 0.18, coneMidLpSt = 0.0;
        double coneMidHpG = 0.10, coneMidHpSt = 0.0;
        double prevMidBand = 0.0;
        double leGOpen = 0.50, leGClosed = 0.35, leState = 0.0;
        double excAtk = 0.002, excRel = 0.00025, excursionEnv = 0.0;

        std::array<double, kReflBufSize> reflBuf {};
        std::array<double, 6> reflTaps { 20.0, 42.0, 69.0, 104.0, 199.0, 310.0 };
        size_t reflWriteIdx = 0;
        double reflLpG = 0.15, reflLpState = 0.0;

        double ironLpG = 0.01, ironLpState = 0.0;
        double postDcG = 0.0005, postDcState = 0.0;
        AdAaSymSat coneMidSat, ironSat;

        std::array<double, kNumBiquads> b0 {}, b1 {}, b2 {}, a1 {}, a2 {}, z1 {}, z2 {};
    };

    // --------------------------------------------------------------------------
    // Phase-Safe Studio Live-Room & Open-Back Spatializer (1x Base Rate)
    // --------------------------------------------------------------------------
    class StudioStereoRoomStage
    {
    public:
        static constexpr int kNumDiff   = 2;
        static constexpr int kNumFdn    = 4;
        static constexpr int kNumErTaps = 8;

        void prepare(double sampleRate)
        {
            fs = std::max(8000.0, sampleRate);
            const double scale = fs / 48000.0;

            constexpr int diffBaseLen[kNumDiff] = { 113, 199 };
            for (int i = 0; i < kNumDiff; ++i)
            {
                const int len = std::max(8, static_cast<int>(std::round(diffBaseLen[i] * scale)));
                diffBuf[i].assign(static_cast<size_t>(len), 0.0);
                diffLen[i] = len;
                diffIdx[i] = 0;
            }

            const size_t minEr = static_cast<size_t>(std::ceil(0.055 * fs)) + 16;
            size_t pow2Er = 256;
            while (pow2Er < minEr) pow2Er <<= 1;
            erBuf.assign(pow2Er, 0.0);
            erMask = pow2Er - 1;
            erWriteIdx = 0;

            constexpr double erMs[kNumErTaps]   = { 6.1, 10.3, 15.7, 21.1, 26.9, 32.3, 37.9, 43.3 };
            constexpr double erMidG[kNumErTaps] = { 0.34, -0.30, 0.26, -0.23, 0.20, -0.17, 0.14, -0.11 };
            constexpr double erSidG[kNumErTaps] = { 0.35,  0.31, -0.27, -0.24, 0.20,  0.17, -0.14, -0.11 };
            const size_t maxErDelay = erMask - 1;
            for (int i = 0; i < kNumErTaps; ++i)
            {
                const size_t d = static_cast<size_t>(std::max(1, static_cast<int>(std::round(erMs[i] * 1e-3 * fs))));
                erDelay[static_cast<size_t>(i)]    = std::min(d, maxErDelay);
                erMidGain[static_cast<size_t>(i)]  = erMidG[i];
                erSideGain[static_cast<size_t>(i)] = erSidG[i];
            }

            constexpr int fdnBaseLen[kNumFdn] = { 1061, 1327, 1657, 2029 };
            for (int i = 0; i < kNumFdn; ++i)
            {
                const int len = std::max(16, static_cast<int>(std::round(fdnBaseLen[i] * scale)));
                fdnBuf[i].assign(static_cast<size_t>(len), 0.0);
                fdnLen[i] = len;
                fdnIdx[i] = 0;
                fdnDampState[i] = 0.0;
            }

            const double kBass = std::tan(std::min(kPi * 190.0 / fs, 1.45));
            bassAnchorG = kBass / (1.0 + kBass);

            const double kRmHp = std::tan(std::min(kPi * 145.0 / fs, 1.45));
            roomInHpG = kRmHp / (1.0 + kRmHp);

            const double kErLp = std::tan(std::min(kPi * 5800.0 / fs, 1.45));
            erLpG = kErLp / (1.0 + kErLp);

            const double kFdnLp = std::tan(std::min(kPi * 4200.0 / fs, 1.45));
            fdnDampG = kFdnLp / (1.0 + kFdnLp);

            const double kAp1 = std::tan(std::min(kPi * 580.0  / fs, 1.45));
            const double kAp2 = std::tan(std::min(kPi * 2100.0 / fs, 1.45));
            apCoeff1 = (kAp1 - 1.0) / (kAp1 + 1.0);
            apCoeff2 = (kAp2 - 1.0) / (kAp2 + 1.0);

            const double kSideTilt = std::tan(std::min(kPi * 1800.0 / fs, 1.45));
            sideTiltG = kSideTilt / (1.0 + kSideTilt);

            reset();
        }

        void reset() noexcept
        {
            for (int i = 0; i < kNumDiff; ++i)
            {
                std::fill(diffBuf[i].begin(), diffBuf[i].end(), 0.0);
                diffIdx[i] = 0;
            }
            std::fill(erBuf.begin(), erBuf.end(), 0.0);
            erWriteIdx = 0;
            for (int i = 0; i < kNumFdn; ++i)
            {
                std::fill(fdnBuf[i].begin(), fdnBuf[i].end(), 0.0);
                fdnIdx[i] = 0;
                fdnDampState[i] = 0.0;
            }
            bassAnchorState1 = 0.0;
            bassAnchorState2 = 0.0;
            roomInHpState1   = 0.0;
            roomInHpState2   = 0.0;
            erMidLpState     = 0.0;
            erSideLpState    = 0.0;
            ap1State         = 0.0;
            ap2State         = 0.0;
            sideTiltState    = 0.0;
            active           = false;
        }

        void sanitize() noexcept
        {
            bassAnchorState1 = flushDenormal(bassAnchorState1);
            bassAnchorState2 = flushDenormal(bassAnchorState2);
            roomInHpState1   = flushDenormal(roomInHpState1);
            roomInHpState2   = flushDenormal(roomInHpState2);
            erMidLpState     = flushDenormal(erMidLpState);
            erSideLpState    = flushDenormal(erSideLpState);
            ap1State         = flushDenormal(ap1State);
            ap2State         = flushDenormal(ap2State);
            sideTiltState    = flushDenormal(sideTiltState);
            for (int i = 0; i < kNumFdn; ++i)
                fdnDampState[i] = flushDenormal(fdnDampState[i]);
        }

        inline void processStereoSample(double& left, double& right, double roomNorm) noexcept
        {
            if (!std::isfinite(left))  left  = 0.0;
            if (!std::isfinite(right)) right = 0.0;
            if (roomNorm <= 0.0005 || erMask == 0 || fdnBuf[0].empty() || diffBuf[0].empty())
            {
                if (active)
                    reset();
                return;
            }

            active = true;

            const double inMid  = 0.5 * (left + right);
            const double inSide = 0.5 * (left - right);

            const double vB1 = (inMid - bassAnchorState1) * bassAnchorG;
            const double lpB1 = vB1 + bassAnchorState1;
            bassAnchorState1 = lpB1 + vB1;
            const double hpB1 = inMid - lpB1;

            const double vB2 = (hpB1 - bassAnchorState2) * bassAnchorG;
            const double lpB2 = vB2 + bassAnchorState2;
            bassAnchorState2 = lpB2 + vB2;
            const double midHigh = hpB1 - lpB2;

            const double ap1Out = apCoeff1 * midHigh + ap1State;
            ap1State = midHigh - apCoeff1 * ap1Out;
            const double ap2Out = apCoeff2 * ap1Out + ap2State;
            ap2State = ap1Out - apCoeff2 * ap2Out;

            const double vT = (ap2Out - sideTiltState) * sideTiltG;
            const double tLp = vT + sideTiltState;
            sideTiltState = tLp + vT;
            const double closeSide = ap2Out + 0.16 * (ap2Out - tLp);

            const double vR1 = (inMid - roomInHpState1) * roomInHpG;
            const double lpR1 = vR1 + roomInHpState1;
            roomInHpState1 = lpR1 + vR1;
            const double hpR1 = inMid - lpR1;

            const double vR2 = (hpR1 - roomInHpState2) * roomInHpG;
            const double lpR2 = vR2 + roomInHpState2;
            roomInHpState2 = lpR2 + vR2;
            const double roomFeed = hpR1 - lpR2;

            constexpr double diffGains[kNumDiff] = { 0.58, 0.52 };
            double diffused = roomFeed;
            for (int i = 0; i < kNumDiff; ++i)
            {
                const int idx = diffIdx[i];
                const double bufOut = diffBuf[i][static_cast<size_t>(idx)];
                const double g = diffGains[i];
                const double temp = diffused + bufOut * g;
                diffBuf[i][static_cast<size_t>(idx)] = temp;
                diffused = bufOut - temp * g;
                const int nextIdx = idx + 1;
                diffIdx[i] = (nextIdx >= diffLen[i]) ? 0 : nextIdx;
            }

            erBuf[erWriteIdx] = diffused;
            double erMidSum  = 0.0;
            double erSideSum = 0.0;
            for (int t = 0; t < kNumErTaps; ++t)
            {
                const double tap = erBuf[(erWriteIdx - erDelay[static_cast<size_t>(t)]) & erMask];
                erMidSum  += tap * erMidGain[static_cast<size_t>(t)];
                erSideSum += tap * erSideGain[static_cast<size_t>(t)];
            }
            erWriteIdx = (erWriteIdx + 1) & erMask;

            const double vEm = (erMidSum - erMidLpState) * erLpG;
            const double erMidOut = vEm + erMidLpState;
            erMidLpState = erMidOut + vEm;

            const double vEs = (erSideSum - erSideLpState) * erLpG;
            const double erSideOut = vEs + erSideLpState;
            erSideLpState = erSideOut + vEs;

            double d[kNumFdn];
            for (int i = 0; i < kNumFdn; ++i)
            {
                const double raw = fdnBuf[i][static_cast<size_t>(fdnIdx[i])];
                const double vD  = (raw - fdnDampState[i]) * fdnDampG;
                const double lp  = vD + fdnDampState[i];
                fdnDampState[i]  = lp + vD;
                d[i] = lp;
            }

            const double h0 = 0.5 * (d[0] + d[1] + d[2] + d[3]);
            const double h1 = 0.5 * (d[0] - d[1] + d[2] - d[3]);
            const double h2 = 0.5 * (d[0] + d[1] - d[2] - d[3]);
            const double h3 = 0.5 * (d[0] - d[1] - d[2] + d[3]);

            const double fb  = 0.74 + 0.10 * roomNorm;
            const double inj = 0.66 * diffused;
            const double nextIn[kNumFdn] = {
                inj + h0 * fb,
                inj + h1 * fb,
                -inj + h2 * fb,
                inj + h3 * fb
            };
            for (int i = 0; i < kNumFdn; ++i)
            {
                fdnBuf[i][static_cast<size_t>(fdnIdx[i])] = nextIn[i];
                const int nextIdx = fdnIdx[i] + 1;
                fdnIdx[i] = (nextIdx >= fdnLen[i]) ? 0 : nextIdx;
            }

            const double fdnMid  = 0.50 * (d[0] + d[3]);
            const double fdnSide = 0.52 * (d[1] - d[2]);

            const double widthAmt = std::pow(roomNorm, 0.72) * 0.22;
            const double erAmt    = std::pow(roomNorm, 0.82) * 0.80;
            const double fdnAmt   = std::pow(roomNorm, 0.85) * 0.92;

            const double roomMid  = erMidOut  * erAmt + fdnMid  * fdnAmt;
            const double roomSide = erSideOut * erAmt + fdnSide * fdnAmt;

            const double dryScale = 1.0 - 0.26 * std::pow(roomNorm, 1.10);
            const double outMid   = inMid  * dryScale + roomMid;
            const double outSide  = inSide + closeSide * widthAmt + roomSide;

            const double levelComp = 1.0 / (1.0 + 0.42 * roomNorm);
            left  = (outMid + outSide) * levelComp;
            right = (outMid - outSide) * levelComp;
        }

    private:
        double fs = 48000.0;
        bool active = false;

        std::vector<double> diffBuf[kNumDiff];
        int diffLen[kNumDiff] = { 8, 8 };
        int diffIdx[kNumDiff] = { 0, 0 };

        std::vector<double> erBuf;
        size_t erMask = 0;
        size_t erWriteIdx = 0;
        std::array<size_t, kNumErTaps> erDelay {};
        std::array<double, kNumErTaps> erMidGain {};
        std::array<double, kNumErTaps> erSideGain {};

        std::vector<double> fdnBuf[kNumFdn];
        int    fdnLen[kNumFdn]       = { 16, 16, 16, 16 };
        int    fdnIdx[kNumFdn]       = { 0, 0, 0, 0 };
        double fdnDampState[kNumFdn] = { 0.0, 0.0, 0.0, 0.0 };

        double bassAnchorG = 0.012, bassAnchorState1 = 0.0, bassAnchorState2 = 0.0;
        double roomInHpG   = 0.009, roomInHpState1   = 0.0, roomInHpState2   = 0.0;
        double erLpG       = 0.29,  erMidLpState     = 0.0, erSideLpState    = 0.0;
        double fdnDampG    = 0.22;
        double apCoeff1    = -0.92, ap1State         = 0.0;
        double apCoeff2    = -0.75, ap2State         = 0.0;
        double sideTiltG   = 0.10,  sideTiltState    = 0.0;
    };
} // namespace VintageAmpDSP

// ==============================================================================
// DEDICATED VST3 AUDIO PROCESSOR (CROSSFIRE '78 SUPADUPA REVERB v9.4.2)
// ==============================================================================
class VintageBlackfaceSuiteAudioProcessor : public juce::AudioProcessor
{
public:
    VintageBlackfaceSuiteAudioProcessor()
        : AudioProcessor(BusesProperties()
                             .withInput("Input", juce::AudioChannelSet::stereo(), true)
                             .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
          apvts(*this, nullptr, "PARAMETERS", createParameterLayout())
    {
        bypassParam   = dynamic_cast<juce::AudioParameterBool*>(apvts.getParameter("bypass"));
        pBypass       = apvts.getRawParameterValue("bypass");
        pInputGain    = apvts.getRawParameterValue("inputGain");
        pBright       = apvts.getRawParameterValue("bright");
        pVolume       = apvts.getRawParameterValue("volume");
        pTreble       = apvts.getRawParameterValue("treble");
        pMiddle       = apvts.getRawParameterValue("middle");
        pBass         = apvts.getRawParameterValue("bass");
        pReverb       = apvts.getRawParameterValue("reverb");
        pSpeed        = apvts.getRawParameterValue("speed");
        pIntensity    = apvts.getRawParameterValue("intensity");
        pMaster       = apvts.getRawParameterValue("master");
        pCabSim       = apvts.getRawParameterValue("cabSim");
        pRoom         = apvts.getRawParameterValue("room");
        pCrossfireMod = apvts.getRawParameterValue("crossfireMod");
    }

    ~VintageBlackfaceSuiteAudioProcessor() override = default;

    juce::AudioProcessorParameter* getBypassParameter() const override
    {
        return bypassParam;
    }

    float getInputPeakLevel() const noexcept
    {
        return inputPeakMeter.load(std::memory_order_relaxed);
    }

    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout()
    {
        std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;

        params.push_back(std::make_unique<juce::AudioParameterBool>(
            juce::ParameterID { "bypass", 1 },
            "Bypass",
            false));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID { "inputGain", 1 },
            "Input Trim",
            juce::NormalisableRange<float>(-24.0f, 24.0f, 0.1f),
            0.0f));

        params.push_back(std::make_unique<juce::AudioParameterBool>(
            juce::ParameterID { "bright", 1 },
            "Bright",
            false));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID { "volume", 1 },
            "Volume",
            juce::NormalisableRange<float>(1.0f, 10.0f, 0.1f),
            6.0f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID { "treble", 1 },
            "Treble",
            juce::NormalisableRange<float>(1.0f, 10.0f, 0.1f),
            6.0f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID { "middle", 1 },
            "Middle",
            juce::NormalisableRange<float>(1.0f, 10.0f, 0.1f),
            4.5f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID { "bass", 1 },
            "Bass",
            juce::NormalisableRange<float>(1.0f, 10.0f, 0.1f),
            4.5f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID { "reverb", 1 },
            "Reverb",
            juce::NormalisableRange<float>(0.0f, 10.0f, 0.1f),
            2.2f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID { "speed", 1 },
            "Speed",
            juce::NormalisableRange<float>(1.0f, 10.0f, 0.1f),
            4.0f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID { "intensity", 1 },
            "Intensity",
            juce::NormalisableRange<float>(0.0f, 10.0f, 0.1f),
            0.0f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID { "master", 1 },
            "Output",
            juce::NormalisableRange<float>(0.0f, 10.0f, 0.1f),
            5.5f));

        params.push_back(std::make_unique<juce::AudioParameterBool>(
            juce::ParameterID { "cabSim", 1 },
            "Cab Sim",
            true));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID { "room", 1 },
            "Room",
            juce::NormalisableRange<float>(0.0f, 100.0f, 1.0f),
            12.0f));

        params.push_back(std::make_unique<juce::AudioParameterBool>(
            juce::ParameterID { "crossfireMod", 1 },
            "Crossfire Mod",
            false));

        return { params.begin(), params.end() };
    }

    void prepareToPlay(double sampleRate, int samplesPerBlock) override
    {
        baseSampleRate = std::max(8000.0, sampleRate);
        preparedMaxBlockSize = std::max(samplesPerBlock, 2048);
        adaaLut = VintageAmpDSP::AdaaTanhLUT::getTable();

        const size_t osFactor = (baseSampleRate <= 60000.0)  ? 2u
                              : (baseSampleRate <= 120000.0) ? 1u
                              : 0u;
        const size_t osMultiplier = static_cast<size_t>(1) << osFactor;
        const double osSampleRate = baseSampleRate * static_cast<double>(osMultiplier);
        useOversampling = (osFactor > 0u);

        const int inCh  = std::max(1, getTotalNumInputChannels());
        const int outCh = std::max(1, getTotalNumOutputChannels());
        dspChannels = (inCh == 1) ? 1 : std::min(2, outCh);

        if (useOversampling)
        {
            oversampler = std::make_unique<juce::dsp::Oversampling<float>>(
                static_cast<size_t>(dspChannels), osFactor,
                juce::dsp::Oversampling<float>::filterHalfBandPolyphaseIIR, true, false);
            oversampler->initProcessing(static_cast<size_t>(preparedMaxBlockSize));
            oversampler->reset();
            reportedLatency = static_cast<int>(std::round(oversampler->getLatencyInSamples()));
        }
        else
        {
            oversampler.reset();
            reportedLatency = 0;
        }

        setLatencySamples(reportedLatency);

        dryDelaySize = static_cast<size_t>(std::max(32, reportedLatency + 32));
        for (int ch = 0; ch < 2; ++ch)
        {
            dryDelayBuf[ch].assign(dryDelaySize, 0.0f);
            dryDelayWrite[ch] = 0;

            prevRevWet1x[ch] = 0.0;

            bPlusLadder[ch].prepare(baseSampleRate);
            inputStopper[ch].prepare(osSampleRate, static_cast<uint32_t>(ch));
            v2aPreamp[ch].prepare(osSampleRate);
            toneStack[ch].prepare(osSampleRate);
            volumeBright[ch].prepare(osSampleRate);
            v2bRecovery[ch].prepare(osSampleRate);
            dryShimmer[ch].prepare(osSampleRate);
            springReverb1x[ch].prepare(baseSampleRate);
            v4bReverbRecovery[ch].prepare(osSampleRate);
            tremolo[ch].prepare(osSampleRate);
            powerAmp[ch].prepare(osSampleRate);
            speakerStage[ch].prepare(baseSampleRate);
        }
        stereoRoom.prepare(baseSampleRate);

        dryScratch.setSize(2, preparedMaxBlockSize, false, true, true);
        osScratch.setSize(2, preparedMaxBlockSize, false, true, true);

        const bool isBypassed = pBypass->load() > 0.5f;
        const double initTrim = static_cast<double>(juce::Decibels::decibelsToGain(pInputGain->load()))
                              * VintageAmpDSP::kHiZInputCalibrationGain;
        const double initMst  = VintageAmpDSP::computeMasterGain(static_cast<double>(pMaster->load()));
        const double initRoom = std::clamp(static_cast<double>(pRoom->load()) / 100.0, 0.0, 1.0);
        roomSmooth.reset(baseSampleRate, 0.015);
        roomSmooth.setCurrentAndTargetValue(initRoom);

        for (int ch = 0; ch < 2; ++ch)
        {
            inputTrimSmooth[ch].reset(baseSampleRate, 0.012);
            masterGainSmooth[ch].reset(baseSampleRate, 0.012);
            bypassWetSmooth[ch].reset(baseSampleRate, 0.015);
            switchFadeSmooth[ch].reset(baseSampleRate, 0.008);
            tremIntSmooth[ch].reset(osSampleRate, 0.015);

            bypassWetSmooth[ch].setCurrentAndTargetValue(isBypassed ? 0.0 : 1.0);
            switchFadeSmooth[ch].setCurrentAndTargetValue(1.0);
            inputTrimSmooth[ch].setCurrentAndTargetValue(initTrim);
            masterGainSmooth[ch].setCurrentAndTargetValue(initMst);
            tremIntSmooth[ch].setCurrentAndTargetValue(0.0);
            springReverb1x[ch].setTargetMix(0.0, true);
        }

        stateInitialized      = false;
        lastCabSimState       = true;
        lastCrossfireModState = false;
        wasFullyBypassed      = isBypassed;
        inputPeakMeter.store(0.0f, std::memory_order_relaxed);
    }

    void releaseResources() override
    {
        if (oversampler != nullptr)
            oversampler->reset();
        stereoRoom.reset();
    }

    bool isBusesLayoutSupported(const BusesLayout& layouts) const override
    {
        const auto& mainIn  = layouts.getMainInputChannelSet();
        const auto& mainOut = layouts.getMainOutputChannelSet();

        if (mainOut != juce::AudioChannelSet::mono() && mainOut != juce::AudioChannelSet::stereo())
            return false;

        return (mainIn == mainOut) || (mainIn == juce::AudioChannelSet::mono() && mainOut == juce::AudioChannelSet::stereo());
    }

    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) override
    {
        juce::ignoreUnused(midiMessages);
        juce::ScopedNoDenormals noDenormals;

        const int totalNumInputChannels  = getTotalNumInputChannels();
        const int totalNumOutputChannels = getTotalNumOutputChannels();
        const int totalSamples           = buffer.getNumSamples();

        if (totalSamples <= 0 || totalNumOutputChannels <= 0 || dryScratch.getNumSamples() <= 0)
            return;

        const int maxChunk = std::min(preparedMaxBlockSize, dryScratch.getNumSamples());
        for (int offset = 0; offset < totalSamples; offset += maxChunk)
        {
            const int chunkSamples = std::min(maxChunk, totalSamples - offset);
            processSubBlock(buffer, offset, chunkSamples, totalNumInputChannels, totalNumOutputChannels);
        }
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "Crossfire Amp Plugin"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 2.5; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return "Default"; }
    void changeProgramName(int, const juce::String&) override {}

    void getStateInformation(juce::MemoryBlock& destData) override
    {
        auto state = apvts.copyState();
        std::unique_ptr<juce::XmlElement> xml(state.createXml());
        if (xml != nullptr)
            copyXmlToBinary(*xml, destData);
    }

    void setStateInformation(const void* data, int sizeInBytes) override
    {
        std::unique_ptr<juce::XmlElement> xmlState(getXmlFromBinary(data, sizeInBytes));
        if (xmlState != nullptr && xmlState->hasTagName(apvts.state.getType()))
            apvts.replaceState(juce::ValueTree::fromXml(*xmlState));
    }

    juce::AudioProcessorValueTreeState apvts;

private:
    void processSubBlock(juce::AudioBuffer<float>& buffer, int startSample, int numSamples,
                         int totalNumInputChannels, int totalNumOutputChannels) noexcept
    {
        const int activeDspCh = std::min({ dspChannels, totalNumOutputChannels, buffer.getNumChannels(), 2 });
        if (activeDspCh <= 0)
            return;

        for (int ch = activeDspCh; ch < std::min(totalNumOutputChannels, buffer.getNumChannels()); ++ch)
        {
            if (!(totalNumInputChannels == 1 && ch == 1))
                buffer.clear(ch, startSample, numSamples);
        }

        const bool isBypassed = pBypass->load() > 0.5f;
        for (int ch = 0; ch < activeDspCh; ++ch)
            bypassWetSmooth[ch].setTargetValue(isBypassed ? 0.0 : 1.0);

        // Latency-aligned dry delay buffer + NaN sanitization at plugin entry
        for (int ch = 0; ch < activeDspCh; ++ch)
        {
            float* inPtr     = buffer.getWritePointer(ch, startSample);
            float* dryOutPtr = dryScratch.getWritePointer(ch);
            auto& dBuf = dryDelayBuf[ch];
            size_t wIdx = dryDelayWrite[ch];

            if (reportedLatency > 0 && dBuf.size() == dryDelaySize)
            {
                for (int i = 0; i < numSamples; ++i)
                {
                    const float safeIn = std::isfinite(inPtr[i]) ? inPtr[i] : 0.0f;
                    inPtr[i]   = safeIn;
                    dBuf[wIdx] = safeIn;
                    const size_t rIdx = (wIdx + dryDelaySize - static_cast<size_t>(reportedLatency)) % dryDelaySize;
                    dryOutPtr[i] = dBuf[rIdx];
                    if (++wIdx >= dryDelaySize) wIdx = 0;
                }
            }
            else
            {
                for (int i = 0; i < numSamples; ++i)
                {
                    const float safeIn = std::isfinite(inPtr[i]) ? inPtr[i] : 0.0f;
                    inPtr[i]     = safeIn;
                    dryOutPtr[i] = safeIn;
                }
            }
            dryDelayWrite[ch] = wIdx;
        }

        // True Zero-CPU Bypass Path
        bool allBypassed = isBypassed;
        for (int ch = 0; ch < activeDspCh; ++ch)
        {
            if (bypassWetSmooth[ch].isSmoothing() || bypassWetSmooth[ch].getCurrentValue() > 0.0001)
                allBypassed = false;
        }

        if (allBypassed)
        {
            if (!wasFullyBypassed)
            {
                const bool curMod = pCrossfireMod->load() > 0.5f;
                for (int ch = 0; ch < 2; ++ch)
                {
                    bPlusLadder[ch].reset(curMod);
                    inputStopper[ch].reset();
                    v2aPreamp[ch].reset();
                    toneStack[ch].reset();
                    volumeBright[ch].reset();
                    v2bRecovery[ch].reset();
                    dryShimmer[ch].reset();
                    springReverb1x[ch].reset();
                    prevRevWet1x[ch] = 0.0;
                    v4bReverbRecovery[ch].reset();
                    tremolo[ch].reset();
                    powerAmp[ch].reset();
                    speakerStage[ch].reset();
                }
                if (oversampler != nullptr)
                    oversampler->reset();
                stereoRoom.reset();
                inputPeakMeter.store(0.0f, std::memory_order_relaxed);
                wasFullyBypassed = true;
            }

            for (int ch = 0; ch < activeDspCh; ++ch)
                buffer.copyFrom(ch, startSample, dryScratch, ch, 0, numSamples);

            if (totalNumInputChannels == 1 && totalNumOutputChannels >= 2 && buffer.getNumChannels() >= 2)
                buffer.copyFrom(1, startSample, buffer, 0, startSample, numSamples);
            return;
        }

        wasFullyBypassed = false;

        const bool cabSimOn     = pCabSim->load() > 0.5f;
        const bool crossfireMod = pCrossfireMod->load() > 0.5f;

        if (!stateInitialized || cabSimOn != lastCabSimState || crossfireMod != lastCrossfireModState)
        {
            if (!stateInitialized || crossfireMod != lastCrossfireModState)
            {
                for (int ch = 0; ch < 2; ++ch)
                {
                    tremolo[ch].reset();
                    bPlusLadder[ch].reset(crossfireMod);
                    powerAmp[ch].reset();
                }
            }
            if (cabSimOn != lastCabSimState)
            {
                for (int ch = 0; ch < 2; ++ch)
                    speakerStage[ch].reset();
                stereoRoom.reset();
            }

            if (stateInitialized)
            {
                for (int ch = 0; ch < 2; ++ch)
                    switchFadeSmooth[ch].setCurrentAndTargetValue(0.0);
            }
            for (int ch = 0; ch < 2; ++ch)
                switchFadeSmooth[ch].setTargetValue(1.0);

            stateInitialized      = true;
            lastCabSimState       = cabSimOn;
            lastCrossfireModState = crossfireMod;
        }

        const double inputTrimTarget = static_cast<double>(juce::Decibels::decibelsToGain(pInputGain->load()))
                                     * VintageAmpDSP::kHiZInputCalibrationGain;
        const bool   brightOn        = pBright->load() > 0.5f;
        const double volDial         = static_cast<double>(pVolume->load());
        const double trebleDial      = static_cast<double>(pTreble->load());
        const double middleDial      = static_cast<double>(pMiddle->load());
        const double bassDial        = static_cast<double>(pBass->load());
        const double reverbDial      = static_cast<double>(pReverb->load());
        const double speedDial       = static_cast<double>(pSpeed->load());
        const double intensDial      = static_cast<double>(pIntensity->load());
        const double masterDial      = static_cast<double>(pMaster->load());
        const double roomNormTarget  = cabSimOn ? std::clamp(static_cast<double>(pRoom->load()) / 100.0, 0.0, 1.0) : 0.0;
        roomSmooth.setTargetValue(roomNormTarget);

        const double volNorm       = std::clamp((volDial    - 1.0) / 9.0, 0.0, 1.0);
        const double tNorm         = std::clamp((trebleDial - 1.0) / 9.0, 0.0, 1.0);
        const double mNorm         = std::clamp((middleDial - 1.0) / 9.0, 0.0, 1.0);
        const double bNorm         = std::clamp((bassDial   - 1.0) / 9.0, 0.0, 1.0);
        const double revNorm       = std::clamp(reverbDial / 10.0, 0.0, 1.0);
        const double revExp        = crossfireMod ? 1.25 : 1.45;
        const double revMixTarget  = std::pow(revNorm, revExp) * (crossfireMod ? 0.44 : 0.42);
        const double tremSpeedHz   = 1.4 + std::clamp((speedDial - 1.0) / 9.0, 0.0, 1.0) * 8.6;
        const double tremIntTarget = std::clamp(intensDial / 10.0, 0.0, 1.0);
        const double masterTarget  = VintageAmpDSP::computeMasterGain(masterDial);

        for (int ch = 0; ch < activeDspCh; ++ch)
        {
            inputTrimSmooth[ch].setTargetValue(inputTrimTarget);
            masterGainSmooth[ch].setTargetValue(masterTarget);
            tremIntSmooth[ch].setTargetValue(tremIntTarget);
            springReverb1x[ch].setTargetMix(revMixTarget, false);
        }

        // --- Stage A (1x Base Rate): Standardized +9.0 dB Hi-Z Input Trim + Peak LED ---
        float blockPeak = 0.0f;
        for (int ch = 0; ch < activeDspCh; ++ch)
        {
            float* ptr = buffer.getWritePointer(ch, startSample);
            if (inputTrimSmooth[ch].isSmoothing())
            {
                for (int i = 0; i < numSamples; ++i)
                {
                    const float s = static_cast<float>(static_cast<double>(ptr[i]) * inputTrimSmooth[ch].getNextValue());
                    ptr[i] = s;
                    blockPeak = std::max(blockPeak, std::abs(s));
                }
            }
            else
            {
                const double g = inputTrimSmooth[ch].getCurrentValue();
                for (int i = 0; i < numSamples; ++i)
                {
                    const float s = static_cast<float>(static_cast<double>(ptr[i]) * g);
                    ptr[i] = s;
                    blockPeak = std::max(blockPeak, std::abs(s));
                }
            }
        }
        const float prevMeter = inputPeakMeter.load(std::memory_order_relaxed);
        const float decay = std::exp(-static_cast<float>(numSamples) / static_cast<float>(0.14 * baseSampleRate));
        const float nextMeter = std::max(blockPeak, prevMeter * decay);
        inputPeakMeter.store(nextMeter < 1.0e-5f ? 0.0f : nextMeter, std::memory_order_relaxed);

        // --- Stage B (Single-Pass Adaptive 4x/2x/1x OS): '78 70W UL Raw/Gritty Tube Core ---
        juce::dsp::AudioBlock<float> fullBlock(buffer);
        auto subBlock = fullBlock.getSubBlock(static_cast<size_t>(startSample), static_cast<size_t>(numSamples))
                                 .getSubsetChannelBlock(0, static_cast<size_t>(activeDspCh));

        const auto* lut = (adaaLut != nullptr) ? adaaLut : VintageAmpDSP::AdaaTanhLUT::getTable();

        auto runAmpCore = [this, lut, crossfireMod, tNorm, mNorm, bNorm,
                           volNorm, brightOn, tremSpeedHz, cabSimOn,
                           numSamples](juce::dsp::AudioBlock<float>& osBlock, size_t osFactor) noexcept
        {
            const size_t nCh         = osBlock.getNumChannels();
            const size_t nBase       = static_cast<size_t>(numSamples);
            const double invOsFactor = 1.0 / static_cast<double>(osFactor);
            const double v1MixBoost  = crossfireMod ? 1.14 : 1.00;

            for (size_t ch = 0; ch < nCh; ++ch)
            {
                if (crossfireMod)
                {
                    // '68 AB763 Super Reverb — Authentic Cesar Diaz Mod
                    // (V1 pulled, Tremolo disconnected, Silicon Diode rectifier)
                    v2aPreamp[ch].setCathodeShelf(8.4, 0.54, 1.00); // 1.5k // 25uF (exact pole 8.4 Hz)
                    v2aPreamp[ch].setMillerCutoff(18000.0);
                    v2aPreamp[ch].setHeadroom(2.10, 1.08, false);
                    v2aPreamp[ch].setParameters(1.25, 0.16, 0.13);

                    // V1 pulled -> V2B sits ALONE on 820R // 25uF: hotter bias, richer H2, full low end!
                    // (Main 1M Volume pot x 120pF Miller LPF is handled directly in VolumeAndBrightStage)
                    v2bRecovery[ch].setCathodeShelf(11.5, 0.68, 1.00);
                    v2bRecovery[ch].setMillerCutoff(15500.0);
                    v2bRecovery[ch].setHeadroom(1.40, 0.72, true);
                    v2bRecovery[ch].setParameters(2.85, 0.28, 0.14);

                    // V1B 220k shunt & Tremolo removed -> V4B 220k series mix drives PI grid (~245k -> 9.5 kHz warm top!)
                    v4bReverbRecovery[ch].setCathodeShelf(8.4, 0.54, 1.00);
                    v4bReverbRecovery[ch].setMillerCutoff(9500.0);
                    v4bReverbRecovery[ch].setHeadroom(1.52, 0.80, true);
                    v4bReverbRecovery[ch].setParameters(1.74, 0.18, 0.12);
                }
                else
                {
                    // '68 AB763 40W Super Reverb — Stock
                    v2aPreamp[ch].setCathodeShelf(8.4, 0.54, 1.00); // 1.5k // 25uF (exact pole 8.4 Hz)
                    v2aPreamp[ch].setMillerCutoff(18500.0);
                    v2aPreamp[ch].setHeadroom(2.20, 1.15, false);
                    v2aPreamp[ch].setParameters(1.22, 0.14, 0.12);

                    // V1B/V2B shared 820R // 25uF (eff 1.64k -> exact pole 15.5 Hz)
                    v2bRecovery[ch].setCathodeShelf(15.5, 0.55, 1.00);
                    v2bRecovery[ch].setMillerCutoff(16500.0);
                    v2bRecovery[ch].setHeadroom(1.48, 0.78, true);
                    v2bRecovery[ch].setParameters(2.65, 0.16, 0.13);

                    // Stock V4B 220k mix || V1B 220k shunt -> ~115k into PI grid (~15.5 kHz)
                    v4bReverbRecovery[ch].setCathodeShelf(8.4, 0.54, 1.00);
                    v4bReverbRecovery[ch].setMillerCutoff(15500.0);
                    v4bReverbRecovery[ch].setHeadroom(1.56, 0.84, true);
                    v4bReverbRecovery[ch].setParameters(1.68, 0.16, 0.11);
                }

                toneStack[ch].updateCoefficients(tNorm, mNorm, bNorm, crossfireMod);
                volumeBright[ch].setTarget(volNorm, brightOn, crossfireMod,
                                           toneStack[ch].getOutputImpedance());
                tremolo[ch].setSpeed(tremSpeedHz);
                powerAmp[ch].setConfiguration(crossfireMod);

                float* samples = osBlock.getChannelPointer(ch);
                const bool runReverb = !springReverb1x[ch].isIdle();

                if (!runReverb)
                {
                    prevRevWet1x[ch] = 0.0;
                    for (size_t baseIdx = 0; baseIdx < nBase; ++baseIdx)
                    {
                        const double b1 = bPlusLadder[ch].b1;
                        const double b2 = bPlusLadder[ch].b2;
                        const double b3 = bPlusLadder[ch].b3;
                        const double b4 = bPlusLadder[ch].b4;
                        const double invB4 = 1.0 / b4;
                        const auto railCache = VintageAmpDSP::PowerAmpStage::makeRailCache(b1, b2, b3, crossfireMod);

                        double currentAcc = 0.0;
                        float* subPtr = samples + baseIdx * osFactor;

                        for (size_t k = 0; k < osFactor; ++k)
                        {
                            const double tremInt = tremIntSmooth[ch].getNextValue();

                            double x = static_cast<double>(subPtr[k]);
                            x = inputStopper[ch].processSample(x, crossfireMod);
                            x = v2aPreamp[ch].processSample(x, b4, invB4, lut);
                            x = toneStack[ch].processSample(x);
                            x = volumeBright[ch].processSample(x);
                            x = v2bRecovery[ch].processSample(x, b4, invB4, lut);
                            x = dryShimmer[ch].processSample(x);
                            x = v4bReverbRecovery[ch].processSample(x * v1MixBoost, b4, invB4, lut);
                            x = tremolo[ch].processSample(x, tremInt, crossfireMod);
                            x = powerAmp[ch].processSample(x, cabSimOn, railCache, lut, currentAcc);
                            subPtr[k] = static_cast<float>(x);
                        }

                        const double currentDemand = std::min(1.0, 0.55 * (currentAcc * invOsFactor));
                        bPlusLadder[ch].step(currentDemand, crossfireMod);
                    }
                }
                else
                {
                    // 샘플 단위 B+ 새그 동기화 (osFactor <= 4)
                    double dryOS[4] = { 0.0, 0.0, 0.0, 0.0 };

                    for (size_t baseIdx = 0; baseIdx < nBase; ++baseIdx)
                    {
                        const double b1 = bPlusLadder[ch].b1;
                        const double b2 = bPlusLadder[ch].b2;
                        const double b3 = bPlusLadder[ch].b3;
                        const double b4 = bPlusLadder[ch].b4;
                        const double invB3 = 1.0 / b3;
                        const double invB4 = 1.0 / b4;
                        const auto railCache = VintageAmpDSP::PowerAmpStage::makeRailCache(b1, b2, b3, crossfireMod);

                        double tapSum = 0.0;
                        float* subPtr = samples + baseIdx * osFactor;

                        for (size_t k = 0; k < osFactor; ++k)
                        {
                            double x = static_cast<double>(subPtr[k]);
                            x = inputStopper[ch].processSample(x, crossfireMod);
                            x = v2aPreamp[ch].processSample(x, b4, invB4, lut);
                            x = toneStack[ch].processSample(x);
                            x = volumeBright[ch].processSample(x);
                            x = v2bRecovery[ch].processSample(x, b4, invB4, lut);
                            tapSum += x;
                            if (k < 4u)
                                dryOS[k] = dryShimmer[ch].processSample(x);
                        }

                        const double w0 = prevRevWet1x[ch];
                        const double w1 = springReverb1x[ch].processWetOnly(
                            tapSum * invOsFactor, crossfireMod, b3, invB3, lut);
                        prevRevWet1x[ch] = w1;

                        double currentAcc = 0.0;
                        for (size_t k = 0; k < osFactor; ++k)
                        {
                            const double tremInt = tremIntSmooth[ch].getNextValue();
                            const double frac    = static_cast<double>(k + 1u) * invOsFactor;
                            const double wet     = w0 + frac * (w1 - w0);
                            const double dryVal  = (k < 4u) ? dryOS[k] : 0.0;

                            double x = dryVal + wet;
                            x = v4bReverbRecovery[ch].processSample(x * v1MixBoost, b4, invB4, lut);
                            x = tremolo[ch].processSample(x, tremInt, crossfireMod);
                            x = powerAmp[ch].processSample(x, cabSimOn, railCache, lut, currentAcc);
                            subPtr[k] = static_cast<float>(x);
                        }

                        const double currentDemand = std::min(1.0, 0.55 * (currentAcc * invOsFactor));
                        bPlusLadder[ch].step(currentDemand, crossfireMod);
                    }
                }
            }
        };

        if (useOversampling && oversampler != nullptr && activeDspCh == dspChannels)
        {
            const size_t osFactor = static_cast<size_t>(oversampler->getOversamplingFactor());
            auto osBlock = oversampler->processSamplesUp(subBlock);
            runAmpCore(osBlock, osFactor);
            oversampler->processSamplesDown(subBlock);
        }
        else if (useOversampling && oversampler != nullptr)
        {
            for (int ch = 0; ch < activeDspCh; ++ch)
                osScratch.copyFrom(ch, 0, buffer, ch, startSample, numSamples);
            for (int ch = activeDspCh; ch < dspChannels; ++ch)
                osScratch.clear(ch, 0, numSamples);

            juce::dsp::AudioBlock<float> scratchFull(osScratch);
            auto scratchSub = scratchFull.getSubBlock(0, static_cast<size_t>(numSamples))
                                         .getSubsetChannelBlock(0, static_cast<size_t>(dspChannels));
            const size_t osFactor = static_cast<size_t>(oversampler->getOversamplingFactor());
            auto osBlock = oversampler->processSamplesUp(scratchSub);
            runAmpCore(osBlock, osFactor);
            oversampler->processSamplesDown(scratchSub);

            for (int ch = 0; ch < activeDspCh; ++ch)
                buffer.copyFrom(ch, startSample, osScratch, ch, 0, numSamples);
        }
        else
        {
            runAmpCore(subBlock, 1u);
        }
        
        // --- Stage C (1x Base Rate): Dynamic 4x10" CTS Open-Back Cab (or Pure DI) + Stereo Room ---
        for (int ch = 0; ch < activeDspCh; ++ch)
        {
            float* ptr = buffer.getWritePointer(ch, startSample);
            if (cabSimOn)
            {
                for (int i = 0; i < numSamples; ++i)
                    ptr[i] = static_cast<float>(speakerStage[ch].processCabSim(static_cast<double>(ptr[i]), crossfireMod));
            }
            else
            {
                for (int i = 0; i < numSamples; ++i)
                    ptr[i] = static_cast<float>(speakerStage[ch].processDiGuard(static_cast<double>(ptr[i])));
            }
        }

        const bool hasStereoOut = (totalNumOutputChannels >= 2 && buffer.getNumChannels() >= 2);

        if (hasStereoOut)
        {
            float* ptrL = buffer.getWritePointer(0, startSample);
            float* ptrR = buffer.getWritePointer(1, startSample);
            const float* dryPtrL = dryScratch.getReadPointer(0);
            const float* dryPtrR = (activeDspCh >= 2) ? dryScratch.getReadPointer(1) : dryScratch.getReadPointer(0);

            for (int i = 0; i < numSamples; ++i)
            {
                double sigL = static_cast<double>(ptrL[i]);
                double sigR = (activeDspCh >= 2) ? static_cast<double>(ptrR[i]) : sigL;

                const double roomAmt = roomSmooth.getNextValue();
                if (cabSimOn)
                    stereoRoom.processStereoSample(sigL, sigR, roomAmt);

                const double mGainL = masterGainSmooth[0].getNextValue();
                const double wetL   = bypassWetSmooth[0].getNextValue();
                const double fadeL  = switchFadeSmooth[0].getNextValue();

                const double mGainR = (activeDspCh >= 2) ? masterGainSmooth[1].getNextValue() : mGainL;
                const double wetR   = (activeDspCh >= 2) ? bypassWetSmooth[1].getNextValue()  : wetL;
                const double fadeR  = (activeDspCh >= 2) ? switchFadeSmooth[1].getNextValue() : fadeL;

                const double yL = VintageAmpDSP::transparentCeiling(sigL * mGainL * fadeL);
                const double yR = VintageAmpDSP::transparentCeiling(sigR * mGainR * fadeR);

                const float outL = static_cast<float>(static_cast<double>(dryPtrL[i]) * (1.0 - wetL) + yL * wetL);
                const float outR = static_cast<float>(static_cast<double>(dryPtrR[i]) * (1.0 - wetR) + yR * wetR);

                ptrL[i] = std::isfinite(outL) ? outL : 0.0f;
                ptrR[i] = std::isfinite(outR) ? outR : 0.0f;
            }
            stereoRoom.sanitize();
        }
        else
        {
            float* ptr = buffer.getWritePointer(0, startSample);
            const float* dryPtr = dryScratch.getReadPointer(0);
            for (int i = 0; i < numSamples; ++i)
            {
                double sigL = static_cast<double>(ptr[i]);
                double sigR = sigL;
                const double roomAmt = roomSmooth.getNextValue();
                if (cabSimOn)
                    stereoRoom.processStereoSample(sigL, sigR, roomAmt);

                const double monoSig = 0.5 * (sigL + sigR);
                const double mGain   = masterGainSmooth[0].getNextValue();
                const double wet     = bypassWetSmooth[0].getNextValue();
                const double fade    = switchFadeSmooth[0].getNextValue();

                const double y   = VintageAmpDSP::transparentCeiling(monoSig * mGain * fade);
                const float outS = static_cast<float>(static_cast<double>(dryPtr[i]) * (1.0 - wet) + y * wet);
                ptr[i] = std::isfinite(outS) ? outS : 0.0f;
            }
            stereoRoom.sanitize();
        }

        for (int ch = 0; ch < activeDspCh; ++ch)
        {
            bPlusLadder[ch].sanitize();
            inputStopper[ch].sanitize();
            v2aPreamp[ch].sanitize();
            toneStack[ch].sanitize();
            volumeBright[ch].sanitize();
            v2bRecovery[ch].sanitize();
            dryShimmer[ch].sanitize();
            springReverb1x[ch].sanitize();
            v4bReverbRecovery[ch].sanitize();
            tremolo[ch].sanitize();
            powerAmp[ch].sanitize();
            speakerStage[ch].sanitize();
        }
    }

    juce::AudioParameterBool* bypassParam = nullptr;
    std::atomic<float>* pBypass       = nullptr;
    std::atomic<float>* pInputGain    = nullptr;
    std::atomic<float>* pBright       = nullptr;
    std::atomic<float>* pVolume       = nullptr;
    std::atomic<float>* pTreble       = nullptr;
    std::atomic<float>* pMiddle       = nullptr;
    std::atomic<float>* pBass         = nullptr;
    std::atomic<float>* pReverb       = nullptr;
    std::atomic<float>* pSpeed        = nullptr;
    std::atomic<float>* pIntensity    = nullptr;
    std::atomic<float>* pMaster       = nullptr;
    std::atomic<float>* pCabSim       = nullptr;
    std::atomic<float>* pRoom         = nullptr;
    std::atomic<float>* pCrossfireMod = nullptr;

    std::atomic<float> inputPeakMeter { 0.0f };

    std::unique_ptr<juce::dsp::Oversampling<float>> oversampler;
    const VintageAmpDSP::AdaaTanhLUT::Entry* adaaLut = nullptr;
    double baseSampleRate = 44100.0;
    int preparedMaxBlockSize = 2048;
    int dspChannels = 1;
    bool useOversampling = true;
    int reportedLatency = 0;

    bool stateInitialized      = false;
    bool lastCabSimState       = true;
    bool lastCrossfireModState = false;
    bool wasFullyBypassed      = false;

    std::vector<float>  dryDelayBuf[2];
    size_t dryDelaySize = 16;
    size_t dryDelayWrite[2] = { 0, 0 };
    juce::AudioBuffer<float> dryScratch;
    juce::AudioBuffer<float> osScratch;

    double prevRevWet1x[2] = { 0.0, 0.0 };

    juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> inputTrimSmooth[2];
    juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> masterGainSmooth[2];
    juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> bypassWetSmooth[2];
    juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> switchFadeSmooth[2];
    juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> tremIntSmooth[2];
    juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> roomSmooth;

    VintageAmpDSP::MultiStageBPlusLadder     bPlusLadder[2];
    VintageAmpDSP::InputGridStopper          inputStopper[2];
    VintageAmpDSP::TriodeStageZDF            v2aPreamp[2];
    VintageAmpDSP::Silverface78ToneStack     toneStack[2];
    VintageAmpDSP::VolumeAndBrightStage      volumeBright[2];
    VintageAmpDSP::TriodeStageZDF            v2bRecovery[2];
    VintageAmpDSP::DryReverbShimmer          dryShimmer[2];
    VintageAmpDSP::DispersiveSpringReverb1x  springReverb1x[2];
    VintageAmpDSP::TriodeStageZDF            v4bReverbRecovery[2];
    VintageAmpDSP::OptoTremolo               tremolo[2];
    VintageAmpDSP::PowerAmpStage             powerAmp[2];
    VintageAmpDSP::DynamicSpeakerStage       speakerStage[2];
    VintageAmpDSP::StudioStereoRoomStage     stereoRoom;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(VintageBlackfaceSuiteAudioProcessor)
};

// ==============================================================================
// JUCE 7 & JUCE 8 WARNING-FREE FONT HELPERS (INCLUDES VINTAGE BRUSH SCRIPT)
// ==============================================================================
static inline juce::Font makePluginFont(const juce::String& family, float height, int styleFlags)
{
#if JUCE_MAJOR_VERSION >= 8
    return juce::Font(juce::FontOptions(family, height, styleFlags));
#else
    return juce::Font(family, height, styleFlags);
#endif
}

static inline juce::String resolveBrushScriptFontName()
{
    const auto available = juce::Font::findAllTypefaceNames();
    const char* preferred[] = {
        "Yellowtail",
        "Kaushan Script",
        "Brush Script MT",
        "Brush Script Std",
        "Snell Roundhand",
        "Segoe Script",
        "Freestyle Script",
        "Lucida Handwriting",
        "Apple Chancery",
        "Zapfino"
    };

    for (const char* name : preferred)
    {
        if (available.contains(juce::String(name), true))
            return juce::String(name);
    }

    return "Georgia";
}

// ==============================================================================
// '78 SILVERFACE CUSTOM LOOK AND FEEL (SKIRTED 1-10 KNOBS + HARDWARE SWITCHES)
// 100% ORIGINAL v9.3 DESIGN PRESERVED
// ==============================================================================
class VintageKnobLookAndFeel : public juce::LookAndFeel_V4
{
public:
    void drawRotarySlider(juce::Graphics& g, int x, int y, int width, int height,
                          float sliderPosProportional, float rotaryStartAngle,
                          float rotaryEndAngle, juce::Slider& slider) override
    {
        auto bounds = juce::Rectangle<float>(static_cast<float>(x), static_cast<float>(y),
                                             static_cast<float>(width), static_cast<float>(height)).reduced(2.0f);
        const bool isMini = bounds.getWidth() < 42.0f;
        const float radius = std::min(bounds.getWidth(), bounds.getHeight()) * 0.5f;
        const float cx = bounds.getCentreX();
        const float cy = bounds.getCentreY();
        const float angle = rotaryStartAngle + sliderPosProportional * (rotaryEndAngle - rotaryStartAngle);

        g.setColour(juce::Colours::black.withAlpha(0.45f));
        g.fillEllipse(cx - radius, cy - radius + (isMini ? 2.0f : 3.0f), radius * 2.0f, radius * 2.0f);

        g.setColour(juce::Colour(0xff101318));
        g.fillEllipse(cx - radius, cy - radius, radius * 2.0f, radius * 2.0f);
        g.setColour(juce::Colour(0xff3b424c));
        g.drawEllipse(cx - radius, cy - radius, radius * 2.0f, radius * 2.0f, isMini ? 1.1f : 1.3f);

        if (!isMini)
        {
            g.setColour(juce::Colour(0xffedf2f7));
            g.setFont(makePluginFont("Arial", 7.2f, juce::Font::bold));
            for (int i = 1; i <= 10; ++i)
            {
                const float norm = static_cast<float>(i - 1) / 9.0f;
                const float a = rotaryStartAngle + norm * (rotaryEndAngle - rotaryStartAngle);
                const float rText = radius * 0.80f;
                const float tx = cx + std::sin(a) * rText;
                const float ty = cy - std::cos(a) * rText;
                g.drawText(juce::String(i), static_cast<int>(tx - 6), static_cast<int>(ty - 5), 12, 10,
                           juce::Justification::centred, false);
            }
        }

        const float bodyR = radius * 0.62f;
        g.setColour(juce::Colour(0xff191d24));
        g.fillEllipse(cx - bodyR, cy - bodyR, bodyR * 2.0f, bodyR * 2.0f);
        g.setColour(juce::Colour(0xff2e343d));
        g.drawEllipse(cx - bodyR, cy - bodyR, bodyR * 2.0f, bodyR * 2.0f, 1.0f);

        const float capR = radius * 0.48f;
        juce::ColourGradient capGrad(juce::Colour(0xfff7f9fc), cx - capR * 0.7f, cy - capR * 0.7f,
                                     juce::Colour(0xff848e99), cx + capR * 0.8f, cy + capR * 0.8f, false);
        g.setGradientFill(capGrad);
        g.fillEllipse(cx - capR, cy - capR, capR * 2.0f, capR * 2.0f);

        juce::Path pointer;
        const float pointerW = isMini ? 1.8f : 2.4f;
        pointer.addRoundedRectangle(-pointerW * 0.5f, -radius * 0.90f, pointerW, radius * 0.44f, 1.0f);
        g.setColour(slider.isEnabled() ? juce::Colours::white : juce::Colours::grey);
        g.fillPath(pointer, juce::AffineTransform::rotation(angle).translated(cx, cy));
    }

    void drawToggleButton(juce::Graphics& g, juce::ToggleButton& button,
                          bool shouldDrawButtonAsHighlighted, bool shouldDrawButtonAsDown) override
    {
        juce::ignoreUnused(shouldDrawButtonAsHighlighted, shouldDrawButtonAsDown);

        if (button.getButtonText() == "BRIGHT_BAT")
        {
            auto bounds = button.getLocalBounds().toFloat();
            const float cx = bounds.getCentreX();
            const float cy = bounds.getCentreY();
            const bool isOn = button.getToggleState();

            for (float sy : { cy - 18.0f, cy + 18.0f })
            {
                juce::ColourGradient screwGrad(juce::Colour(0xffe2e8f0), cx - 3.0f, sy - 3.0f,
                                               juce::Colour(0xff475569), cx + 3.0f, sy + 3.0f, false);
                g.setGradientFill(screwGrad);
                g.fillEllipse(cx - 3.5f, sy - 3.5f, 7.0f, 7.0f);
                g.setColour(juce::Colour(0xff1e293b));
                g.drawEllipse(cx - 3.5f, sy - 3.5f, 7.0f, 7.0f, 0.8f);
                g.drawLine(cx - 1.8f, sy - 1.0f, cx + 1.8f, sy + 1.0f, 0.9f);
            }

            auto bezel = juce::Rectangle<float>(cx - 7.5f, cy - 12.5f, 15.0f, 25.0f);
            juce::ColourGradient bezelGrad(juce::Colour(0xfff1f5f9), bezel.getX(), bezel.getY(),
                                           juce::Colour(0xff64748b), bezel.getX(), bezel.getBottom(), false);
            g.setGradientFill(bezelGrad);
            g.fillRoundedRectangle(bezel, 1.8f);
            g.setColour(juce::Colour(0xff1e293b));
            g.drawRoundedRectangle(bezel, 1.8f, 0.9f);

            auto slot = bezel.reduced(2.4f, 2.6f);
            g.setColour(juce::Colour(0xff08090b));
            g.fillRoundedRectangle(slot, 1.0f);

            const float nubY = isOn ? (slot.getY() + 1.0f) : (slot.getBottom() - 10.0f);
            auto nub = juce::Rectangle<float>(slot.getX() + 0.7f, nubY, slot.getWidth() - 1.4f, 9.0f);
            g.setColour(juce::Colour(0xff1e2228));
            g.fillRoundedRectangle(nub, 1.0f);
            g.setColour(juce::Colour(0xff525b68));
            g.drawRoundedRectangle(nub, 1.0f, 0.7f);

            g.setColour(juce::Colour(0xff3b424e));
            for (int r = 1; r <= 3; ++r)
            {
                const float ry = nub.getY() + (nub.getHeight() * r / 4.0f);
                g.drawLine(nub.getX() + 1.2f, ry, nub.getRight() - 1.2f, ry, 0.8f);
            }
            return;
        }

        if (button.getButtonText() == "CROSSFIRE_BAT")
        {
            auto bounds = button.getLocalBounds().toFloat();
            const float cx = bounds.getCentreX();
            const float cy = bounds.getCentreY();
            const bool isOn = button.getToggleState();

            juce::ColourGradient bezelGrad(juce::Colour(0xfff8fafc), cx - 9.5f, cy - 9.5f,
                                           juce::Colour(0xff475569), cx + 9.5f, cy + 9.5f, false);
            g.setGradientFill(bezelGrad);
            g.fillEllipse(cx - 10.5f, cy - 10.5f, 21.0f, 21.0f);
            g.setColour(juce::Colour(0xff1e293b));
            g.drawEllipse(cx - 10.5f, cy - 10.5f, 21.0f, 21.0f, 1.0f);

            juce::Path hexNut;
            for (int i = 0; i < 6; ++i)
            {
                const float a = static_cast<float>(i) * (static_cast<float>(VintageAmpDSP::kPi) / 3.0f);
                const float px = cx + std::cos(a) * 7.8f;
                const float py = cy + std::sin(a) * 7.8f;
                if (i == 0) hexNut.startNewSubPath(px, py);
                else        hexNut.lineTo(px, py);
            }
            hexNut.closeSubPath();
            g.setColour(juce::Colour(0xffcbd5e1));
            g.fillPath(hexNut);
            g.setColour(juce::Colour(0xff334155));
            g.strokePath(hexNut, juce::PathStrokeType(0.9f));

            g.setColour(juce::Colour(0xff0b0c0e));
            g.fillEllipse(cx - 4.0f, cy - 4.0f, 8.0f, 8.0f);

            const float dir  = isOn ? -1.0f : 1.0f;
            const float tipY = cy + dir * 13.5f;
            juce::Path shaft;
            shaft.startNewSubPath(cx - 1.65f, cy);
            shaft.lineTo(cx - 2.85f, tipY);
            shaft.lineTo(cx + 2.85f, tipY);
            shaft.lineTo(cx + 1.65f, cy);
            shaft.closeSubPath();

            g.setColour(juce::Colours::black.withAlpha(0.40f));
            g.fillPath(shaft, juce::AffineTransform::translation(1.4f, 1.6f));
            g.fillEllipse(cx - 3.1f + 1.4f, tipY - 3.1f + 1.6f, 6.2f, 6.2f);

            juce::ColourGradient batGrad(juce::Colour(0xff64748b), cx - 3.0f, cy,
                                         juce::Colour(0xff334155), cx + 3.0f, cy, false);
            batGrad.addColour(0.28, juce::Colours::white);
            batGrad.addColour(0.58, juce::Colour(0xffcbd5e1));
            g.setGradientFill(batGrad);
            g.fillPath(shaft);
            g.setColour(juce::Colours::white.withAlpha(0.75f));
            g.drawLine(cx - 0.85f, cy + dir * 1.4f, cx - 1.25f, tipY - dir * 1.0f, 0.85f);
            g.setColour(juce::Colour(0xff1e293b));
            g.strokePath(shaft, juce::PathStrokeType(0.75f));

            juce::ColourGradient tipGrad(juce::Colours::white, cx - 1.6f, tipY - 1.6f,
                                         juce::Colour(0xff475569), cx + 2.8f, tipY + 2.8f, true);
            g.setGradientFill(tipGrad);
            g.fillEllipse(cx - 3.2f, tipY - 3.2f, 6.4f, 6.4f);
            g.setColour(juce::Colour(0xff1e293b));
            g.drawEllipse(cx - 3.2f, tipY - 3.2f, 6.4f, 6.4f, 0.8f);
            return;
        }

        if (button.getButtonText() == "CAB_JACK")
        {
            auto bounds = button.getLocalBounds().toFloat();
            const float jx = bounds.getX() + 14.0f;
            const float cy = bounds.getCentreY();
            const bool isPlugged = button.getToggleState();

            juce::Path hexNut;
            for (int i = 0; i < 6; ++i)
            {
                const float a = static_cast<float>(i) * (static_cast<float>(VintageAmpDSP::kPi) / 3.0f);
                const float px = jx + std::cos(a) * 11.2f;
                const float py = cy + std::sin(a) * 11.2f;
                if (i == 0) hexNut.startNewSubPath(px, py);
                else        hexNut.lineTo(px, py);
            }
            hexNut.closeSubPath();
            juce::ColourGradient nutGrad(juce::Colour(0xfff8fafc), jx - 10.0f, cy - 10.0f,
                                         juce::Colour(0xff64748b), jx + 10.0f, cy + 10.0f, false);
            g.setGradientFill(nutGrad);
            g.fillPath(hexNut);
            g.setColour(juce::Colour(0xff1e293b));
            g.strokePath(hexNut, juce::PathStrokeType(1.0f));

            g.setColour(juce::Colour(0xffcbd5e1));
            g.fillEllipse(jx - 8.0f, cy - 8.0f, 16.0f, 16.0f);
            g.setColour(juce::Colour(0xff07080a));
            g.fillEllipse(jx - 4.8f, cy - 4.8f, 9.6f, 9.6f);
            g.setColour(juce::Colour(0xff334155));
            g.drawEllipse(jx - 4.8f, cy - 4.8f, 9.6f, 9.6f, 1.0f);

            if (isPlugged)
            {
                g.setColour(juce::Colour(0xffe2e8f0));
                g.fillRect(jx - 1.0f, cy - 5.0f, 4.0f, 10.0f);
                g.setColour(juce::Colour(0xff334155));
                g.drawRect(jx - 1.0f, cy - 5.0f, 4.0f, 10.0f, 0.8f);

                auto barrel = juce::Rectangle<float>(jx + 3.0f, cy - 6.2f, 15.5f, 12.4f);
                juce::ColourGradient barrelGrad(juce::Colour(0xff94a3b8), barrel.getX(), barrel.getY(),
                                                juce::Colour(0xffffffff), barrel.getX(), barrel.getCentreY(), false);
                g.setGradientFill(barrelGrad);
                g.fillRoundedRectangle(barrel, 2.0f);
                g.setColour(juce::Colour(0xff334155));
                g.drawRoundedRectangle(barrel, 2.0f, 0.9f);

                g.setColour(juce::Colour(0xff475569));
                g.drawLine(jx + 7.5f, cy - 4.8f, jx + 7.5f, cy + 4.8f, 1.0f);
                g.drawLine(jx + 13.0f, cy - 4.8f, jx + 13.0f, cy + 4.8f, 1.0f);

                g.setColour(juce::Colour(0xff14161a));
                g.fillRoundedRectangle(jx + 18.5f, cy - 4.2f, 6.0f, 8.4f, 1.5f);

                g.setColour(juce::Colour(0xff252930));
                g.fillRoundedRectangle(jx + 24.5f, cy - 2.8f, 24.0f, 5.6f, 2.4f);
                g.setColour(juce::Colour(0xff475569));
                for (float wx = jx + 27.5f; wx < jx + 45.5f; wx += 4.5f)
                    g.drawLine(wx, cy - 2.0f, wx + 2.5f, cy + 2.0f, 1.0f);
            }
            return;
        }

        LookAndFeel_V4::drawToggleButton(g, button, shouldDrawButtonAsHighlighted, shouldDrawButtonAsDown);
    }
};

// ==============================================================================
// '78 SILVERFACE COMBO AMP UI EDITOR v9.4.2 (880x345, 100% ORIGINAL v9.3 DESIGN)
// ==============================================================================
class VintageBlackfaceSuiteAudioProcessorEditor : public juce::AudioProcessorEditor,
                                                  private juce::Timer
{
public:
    explicit VintageBlackfaceSuiteAudioProcessorEditor(VintageBlackfaceSuiteAudioProcessor& p)
        : AudioProcessorEditor(&p),
          audioProcessor(p),
          scriptFontName(resolveBrushScriptFontName())
    {
        auto setupKnob = [this](juce::Slider& slider, juce::Label& label, const juce::String& text, double defaultVal)
        {
            slider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
            slider.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
            slider.setDoubleClickReturnValue(true, defaultVal);
            slider.setLookAndFeel(&vintageLookAndFeel);
            addAndMakeVisible(slider);

            label.setText(text, juce::dontSendNotification);
            label.setFont(makePluginFont("Arial", 9.5f, juce::Font::bold));
            label.setColour(juce::Label::textColourId, juce::Colour(0xff0b1c36));
            label.setJustificationType(juce::Justification::centred);
            addAndMakeVisible(label);
        };

        setupKnob(volumeSlider,    volumeLabel,    "VOLUME",    6.0);
        setupKnob(trebleSlider,    trebleLabel,    "TREBLE",    6.0);
        setupKnob(middleSlider,    middleLabel,    "MIDDLE",    4.5);
        setupKnob(bassSlider,      bassLabel,      "BASS",      4.5);
        setupKnob(reverbSlider,    reverbLabel,    "REVERB",    2.2);
        setupKnob(speedSlider,     speedLabel,     "SPEED",     4.0);
        setupKnob(intensitySlider, intensityLabel, "INTENSITY", 0.0);
        setupKnob(masterSlider,    masterLabel,    "OUTPUT",    5.5);

        inputTrimSlider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        inputTrimSlider.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
        inputTrimSlider.setDoubleClickReturnValue(true, 0.0);
        inputTrimSlider.setLookAndFeel(&vintageLookAndFeel);
        addAndMakeVisible(inputTrimSlider);

        inputTrimLabel.setText("IN TRIM\n0.0 dB", juce::dontSendNotification);
        inputTrimLabel.setFont(makePluginFont("Arial", 8.5f, juce::Font::bold));
        inputTrimLabel.setColour(juce::Label::textColourId, juce::Colour(0xff0b1c36));
        inputTrimLabel.setJustificationType(juce::Justification::centred);
        addAndMakeVisible(inputTrimLabel);

        modButton.setButtonText("CROSSFIRE_BAT");
        modButton.setLookAndFeel(&vintageLookAndFeel);
        addAndMakeVisible(modButton);

        modLabel.setText("MOD", juce::dontSendNotification);
        modLabel.setFont(makePluginFont("Arial", 9.0f, juce::Font::bold));
        modLabel.setColour(juce::Label::textColourId, juce::Colour(0xff1e3a5f));
        modLabel.setJustificationType(juce::Justification::centred);
        modLabel.setInterceptsMouseClicks(false, false);
        addAndMakeVisible(modLabel);

        brightButton.setButtonText("BRIGHT_BAT");
        brightButton.setLookAndFeel(&vintageLookAndFeel);
        addAndMakeVisible(brightButton);

        brightLabel.setText("BRIGHT", juce::dontSendNotification);
        brightLabel.setFont(makePluginFont("Arial", 8.5f, juce::Font::bold));
        brightLabel.setColour(juce::Label::textColourId, juce::Colour(0xff0b1c36));
        brightLabel.setJustificationType(juce::Justification::centred);
        addAndMakeVisible(brightLabel);

        roomSlider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        roomSlider.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
        roomSlider.setDoubleClickReturnValue(true, 12.0);
        roomSlider.setLookAndFeel(&vintageLookAndFeel);
        addAndMakeVisible(roomSlider);

        roomLabel.setText("ROOM\n12%", juce::dontSendNotification);
        roomLabel.setFont(makePluginFont("Arial", 9.0f, juce::Font::bold));
        roomLabel.setColour(juce::Label::textColourId, juce::Colours::white);
        roomLabel.setJustificationType(juce::Justification::centredLeft);
        roomLabel.setInterceptsMouseClicks(false, false);
        addAndMakeVisible(roomLabel);

        cabLabel.setText("CAB SIM", juce::dontSendNotification);
        cabLabel.setFont(makePluginFont("Arial", 10.5f, juce::Font::bold));
        cabLabel.setColour(juce::Label::textColourId, juce::Colours::white);
        cabLabel.setJustificationType(juce::Justification::centredRight);
        cabLabel.setInterceptsMouseClicks(false, false);
        addAndMakeVisible(cabLabel);

        cabButton.setButtonText("CAB_JACK");
        cabButton.setLookAndFeel(&vintageLookAndFeel);
        addAndMakeVisible(cabButton);

        inTrimAttach = std::make_unique<SliderAttachment>(audioProcessor.apvts, "inputGain", inputTrimSlider);
        volAttach    = std::make_unique<SliderAttachment>(audioProcessor.apvts, "volume", volumeSlider);
        trebAttach   = std::make_unique<SliderAttachment>(audioProcessor.apvts, "treble", trebleSlider);
        midAttach    = std::make_unique<SliderAttachment>(audioProcessor.apvts, "middle", middleSlider);
        bassAttach   = std::make_unique<SliderAttachment>(audioProcessor.apvts, "bass", bassSlider);
        revAttach    = std::make_unique<SliderAttachment>(audioProcessor.apvts, "reverb", reverbSlider);
        spdAttach    = std::make_unique<SliderAttachment>(audioProcessor.apvts, "speed", speedSlider);
        intAttach    = std::make_unique<SliderAttachment>(audioProcessor.apvts, "intensity", intensitySlider);
        mstAttach    = std::make_unique<SliderAttachment>(audioProcessor.apvts, "master", masterSlider);
        brightAttach = std::make_unique<ButtonAttachment>(audioProcessor.apvts, "bright", brightButton);
        modAttach    = std::make_unique<ButtonAttachment>(audioProcessor.apvts, "crossfireMod", modButton);
        cabAttach    = std::make_unique<ButtonAttachment>(audioProcessor.apvts, "cabSim", cabButton);
        roomAttach   = std::make_unique<SliderAttachment>(audioProcessor.apvts, "room", roomSlider);

        setOpaque(true);
        setSize(880, 345);
        syncVisualStateFromParams(true);
        startTimerHz(15);
    }

    ~VintageBlackfaceSuiteAudioProcessorEditor() override
    {
        stopTimer();
        inputTrimSlider.setLookAndFeel(nullptr);
        volumeSlider.setLookAndFeel(nullptr);
        trebleSlider.setLookAndFeel(nullptr);
        middleSlider.setLookAndFeel(nullptr);
        bassSlider.setLookAndFeel(nullptr);
        reverbSlider.setLookAndFeel(nullptr);
        speedSlider.setLookAndFeel(nullptr);
        intensitySlider.setLookAndFeel(nullptr);
        masterSlider.setLookAndFeel(nullptr);
        brightButton.setLookAndFeel(nullptr);
        modButton.setLookAndFeel(nullptr);
        cabButton.setLookAndFeel(nullptr);
        roomSlider.setLookAndFeel(nullptr);
    }

    void paint(juce::Graphics& g) override
    {
        if (cachedBackground.isValid())
        {
            g.drawImage(cachedBackground,
                        getLocalBounds().toFloat(),
                        juce::RectanglePlacement::stretchToFit);
        }

        const bool isBypassed  = audioProcessor.apvts.getRawParameterValue("bypass")->load() > 0.5f;
        const bool isModActive = audioProcessor.apvts.getRawParameterValue("crossfireMod")->load() > 0.5f;

        {
            const juce::Rectangle<float> ledRect(68.0f, 52.0f, 8.0f, 8.0f);
            g.setColour(juce::Colour(0xff334155));
            g.fillEllipse(ledRect.expanded(1.4f));

            juce::Colour ledCol(0xff1e293b);
            if (!isBypassed)
            {
                if (lastRenderedMeterBand == 1)      ledCol = juce::Colour(0xff22c55e);
                else if (lastRenderedMeterBand == 2) ledCol = juce::Colour(0xfff59e0b);
                else if (lastRenderedMeterBand == 3) ledCol = juce::Colour(0xffef4444);
            }
            g.setColour(ledCol);
            g.fillEllipse(ledRect);
            if (lastRenderedMeterBand > 0 && !isBypassed)
            {
                g.setColour(juce::Colours::white.withAlpha(0.55f));
                g.fillEllipse(ledRect.getX() + 1.8f, ledRect.getY() + 1.5f, 2.4f, 2.0f);
            }
        }

        {
            juce::Graphics::ScopedSaveState ss(g);
            const bool isFallback = (scriptFontName == "Georgia");
            const int  styleFlags = isFallback ? (juce::Font::bold | juce::Font::italic) : juce::Font::plain;
            const float line1Size = isFallback ? 20.0f : 26.0f;
            const float line2Size = isFallback ? 17.5f : 23.0f;

            const float sx = 678.0f;
            const float sy = 90.0f;
            g.addTransform(juce::AffineTransform::rotation(-0.07f, sx, sy));

            const juce::String line1 = "SupaDupa";
            const juce::String line2 = "Reverb-Amp";

            g.setColour(juce::Colours::white.withAlpha(0.50f));
            g.setFont(makePluginFont(scriptFontName, line1Size, styleFlags));
            g.drawFittedText(line1, static_cast<int>(sx + 1), static_cast<int>(sy - 21), 124, 28, juce::Justification::centredLeft, 1);
            g.setFont(makePluginFont(scriptFontName, line2Size, styleFlags));
            g.drawFittedText(line2, static_cast<int>(sx + 7), static_cast<int>(sy + 2), 118, 26, juce::Justification::centredLeft, 1);

            g.setColour(isModActive ? juce::Colour(0xffb45309) : juce::Colour(0xff0b5ea8));
            g.setFont(makePluginFont(scriptFontName, line1Size, styleFlags));
            g.drawFittedText(line1, static_cast<int>(sx), static_cast<int>(sy - 22), 124, 28, juce::Justification::centredLeft, 1);
            g.setFont(makePluginFont(scriptFontName, line2Size, styleFlags));
            g.drawFittedText(line2, static_cast<int>(sx + 6), static_cast<int>(sy + 1), 118, 26, juce::Justification::centredLeft, 1);
        }

        jewelBounds = juce::Rectangle<float>(812.0f, 82.0f, 24.0f, 24.0f);

        juce::ColourGradient bezelG(juce::Colour(0xfff8fafc), jewelBounds.getX() - 3.0f, jewelBounds.getY() - 3.0f,
                                    juce::Colour(0xff475569), jewelBounds.getRight() + 3.0f, jewelBounds.getBottom() + 3.0f, false);
        g.setGradientFill(bezelG);
        g.fillEllipse(jewelBounds.expanded(3.5f));
        g.setColour(juce::Colour(0xff1e293b));
        g.drawEllipse(jewelBounds.expanded(3.5f), 1.2f);

        const float jcx = jewelBounds.getCentreX();
        const float jcy = jewelBounds.getCentreY();
        const float jr  = jewelBounds.getWidth() * 0.5f;

        if (isBypassed)
        {
            juce::ColourGradient jewelOff(juce::Colour(0xff4c535d), jcx, jcy,
                                          juce::Colour(0xff15171b), jewelBounds.getX(), jewelBounds.getY(), true);
            g.setGradientFill(jewelOff);
            g.fillEllipse(jewelBounds);
        }
        else
        {
            const juce::Colour cInner = isModActive ? juce::Colour(0xffffeb99) : juce::Colour(0xffff6b78);
            const juce::Colour cOuter = isModActive ? juce::Colour(0xff9e5200) : juce::Colour(0xff6b0610);
            juce::ColourGradient jewelGlow(cInner, jcx - 1.5f, jcy - 1.5f,
                                           cOuter, jewelBounds.getX(), jewelBounds.getY(), true);
            g.setGradientFill(jewelGlow);
            g.fillEllipse(jewelBounds);
        }

        juce::Path upperFacet;
        upperFacet.startNewSubPath(jcx, jcy - jr + 0.8f);
        upperFacet.lineTo(jcx + jr * 0.58f, jcy - jr * 0.40f);
        upperFacet.lineTo(jcx, jcy);
        upperFacet.lineTo(jcx - jr * 0.58f, jcy - jr * 0.40f);
        upperFacet.closeSubPath();
        g.setColour(juce::Colours::white.withAlpha(0.18f));
        g.fillPath(upperFacet);

        juce::Path lowerFacet;
        lowerFacet.startNewSubPath(jcx, jcy + jr - 0.8f);
        lowerFacet.lineTo(jcx + jr * 0.58f, jcy + jr * 0.40f);
        lowerFacet.lineTo(jcx, jcy);
        lowerFacet.lineTo(jcx - jr * 0.58f, jcy + jr * 0.40f);
        lowerFacet.closeSubPath();
        g.setColour(juce::Colours::black.withAlpha(0.22f));
        g.fillPath(lowerFacet);

        if (!isBypassed)
        {
            g.setColour(juce::Colours::white.withAlpha(0.58f));
            g.fillEllipse(jewelBounds.getX() + 5.2f, jewelBounds.getY() + 4.8f, 6.0f, 4.2f);
        }

        if (isBypassed)
        {
            g.setColour(juce::Colours::black.withAlpha(0.38f));
            g.fillRoundedRectangle(24.0f, 44.0f, 774.0f, 114.0f, 4.0f);
        }
    }

    void mouseDown(const juce::MouseEvent& e) override
    {
        if (jewelBounds.expanded(7.0f).contains(e.position))
        {
            if (auto* param = audioProcessor.apvts.getParameter("bypass"))
            {
                const bool current = param->getValue() > 0.5f;
                param->beginChangeGesture();
                param->setValueNotifyingHost(current ? 0.0f : 1.0f);
                param->endChangeGesture();
                repaint();
            }
        }
    }

    void timerCallback() override
    {
        syncVisualStateFromParams(false);
    }

    void resized() override
    {
        inputTrimSlider.setBounds(34, 62, 34, 34);
        inputTrimLabel.setBounds(24, 100, 54, 24);
        modButton.setBounds(82, 62, 28, 40);
        modLabel.setBounds(74, 106, 44, 14);

        brightLabel.setBounds(126, 56, 38, 12);
        brightButton.setBounds(132, 68, 26, 48);

        const int knobY    = 60;
        const int labelY   = 124;
        const int knobSize = 58;
        const int startX   = 168;
        const int spacing  = 63;

        juce::Slider* sliders[] = {
            &volumeSlider, &trebleSlider, &middleSlider, &bassSlider,
            &reverbSlider, &speedSlider, &intensitySlider, &masterSlider
        };
        juce::Label* labels[] = {
            &volumeLabel, &trebleLabel, &middleLabel, &bassLabel,
            &reverbLabel, &speedLabel, &intensityLabel, &masterLabel
        };

        for (int i = 0; i < 8; ++i)
        {
            const int x = startX + i * spacing;
            sliders[i]->setBounds(x, knobY, knobSize, knobSize);
            labels[i]->setBounds(x - 4, labelY, knobSize + 8, 16);
        }

        roomSlider.setBounds(590, 285, 34, 34);
        roomLabel.setBounds(629, 287, 54, 30);
        cabLabel.setBounds(698, 292, 66, 20);
        cabButton.setBounds(770, 285, 56, 34);
        jewelBounds = juce::Rectangle<float>(812.0f, 82.0f, 24.0f, 24.0f);

        rebuildStaticBackground();
        repaint();
    }

private:
    void syncVisualStateFromParams(bool forceAll)
    {
        const bool  isBypassed  = audioProcessor.apvts.getRawParameterValue("bypass")->load() > 0.5f;
        const bool  isModActive = audioProcessor.apvts.getRawParameterValue("crossfireMod")->load() > 0.5f;
        const bool  isCabActive = audioProcessor.apvts.getRawParameterValue("cabSim")->load() > 0.5f;
        const float trimDb      = audioProcessor.apvts.getRawParameterValue("inputGain")->load();
        const float roomPct     = audioProcessor.apvts.getRawParameterValue("room")->load();
        const float inPeak      = audioProcessor.getInputPeakLevel();

        int meterBand = 0;
        if (!isBypassed)
        {
            if (inPeak >= 0.70f)       meterBand = 3;
            else if (inPeak >= 0.31f)  meterBand = 2;
            else if (inPeak >= 0.015f) meterBand = 1;
        }

        bool needsFullRepaint = forceAll;
        bool needsLedRepaint  = false;

        if (forceAll || std::abs(trimDb - lastRenderedTrim) > 0.04f)
        {
            lastRenderedTrim = trimDb;
            const juce::String trimStr = "IN TRIM\n" + juce::String(trimDb > 0.05f ? "+" : "") + juce::String(trimDb, 1) + " dB";
            inputTrimLabel.setText(trimStr, juce::dontSendNotification);
        }

        if (forceAll || isModActive != lastRenderedMod)
        {
            lastRenderedMod = isModActive;
            speedSlider.setEnabled(!isModActive);
            intensitySlider.setEnabled(!isModActive);
            speedSlider.setAlpha(isModActive ? 0.35f : 1.0f);
            intensitySlider.setAlpha(isModActive ? 0.35f : 1.0f);
            speedLabel.setAlpha(isModActive ? 0.45f : 1.0f);
            intensityLabel.setAlpha(isModActive ? 0.45f : 1.0f);
            modLabel.setColour(juce::Label::textColourId,
                               isModActive ? juce::Colour(0xffb45309) : juce::Colour(0xff1e3a5f));
            needsFullRepaint = true;
        }

        if (forceAll || std::abs(roomPct - lastRenderedRoom) > 0.4f)
        {
            lastRenderedRoom = roomPct;
            const int rInt = static_cast<int>(std::round(roomPct));
            const juce::String roomStr = (rInt <= 0) ? "ROOM\nMONO" : ("ROOM\n" + juce::String(rInt) + "%");
            roomLabel.setText(roomStr, juce::dontSendNotification);
        }

        if (forceAll || isCabActive != lastRenderedCab)
        {
            lastRenderedCab = isCabActive;
            cabLabel.setColour(juce::Label::textColourId,
                               isCabActive ? juce::Colours::white : juce::Colour(0xff64748b));
            roomSlider.setEnabled(isCabActive);
            roomSlider.setAlpha(isCabActive ? 1.0f : 0.35f);
            roomLabel.setColour(juce::Label::textColourId,
                                isCabActive ? juce::Colours::white : juce::Colour(0xff64748b));
        }

        if (forceAll || isBypassed != lastRenderedBypass)
        {
            lastRenderedBypass = isBypassed;
            needsFullRepaint = true;
        }

        if (meterBand != lastRenderedMeterBand)
        {
            lastRenderedMeterBand = meterBand;
            needsLedRepaint = true;
        }

        if (needsFullRepaint)
            repaint();
        else if (needsLedRepaint)
            repaint(64, 48, 16, 16);
    }

    void rebuildStaticBackground()
    {
        const int w = getWidth();
        const int h = getHeight();
        if (w <= 0 || h <= 0)
            return;

        constexpr float kHiDpiScale = 2.0f;
        cachedBackground = juce::Image(juce::Image::RGB,
                                       static_cast<int>(w * kHiDpiScale),
                                       static_cast<int>(h * kHiDpiScale),
                                       true);
        juce::Graphics g(cachedBackground);
        g.addTransform(juce::AffineTransform::scale(kHiDpiScale));

        juce::ColourGradient tolexGrad(juce::Colour(0xff23262b), 0.0f, 0.0f,
                                       juce::Colour(0xff0d0f12), 0.0f, static_cast<float>(h), false);
        g.setGradientFill(tolexGrad);
        g.fillAll();

        uint32_t seed = 0x517cc1b7u;
        auto nextRand = [&seed]() noexcept -> uint32_t
        {
            seed = seed * 1664525u + 1013904223u;
            return seed;
        };

        for (int py = 0; py < h; py += 2)
        {
            for (int px = 0; px < w; px += 2)
            {
                if (px > 24 && px < w - 24 && py > 44)
                    continue;
                const uint32_t r = nextRand() >> 24;
                if (r > 185)
                {
                    g.setColour(juce::Colours::white.withAlpha(0.045f));
                    g.fillRect(px, py, 2, 2);
                }
                else if (r < 65)
                {
                    g.setColour(juce::Colours::black.withAlpha(0.28f));
                    g.fillRect(px, py, 2, 2);
                }
            }
        }

        g.setColour(juce::Colours::white.withAlpha(0.11f));
        g.drawHorizontalLine(1, 4.0f, static_cast<float>(w - 4));
        g.setColour(juce::Colours::black.withAlpha(0.65f));
        g.drawRoundedRectangle(1.0f, 1.0f, static_cast<float>(w - 2), static_cast<float>(h - 2), 6.0f, 2.0f);

        for (float cx : { 26.0f, static_cast<float>(w - 78) })
        {
            juce::ColourGradient trimG(juce::Colour(0xffcbd5e1), cx, 10.0f,
                                       juce::Colour(0xff334155), cx, 24.0f, false);
            g.setGradientFill(trimG);
            g.fillRoundedRectangle(cx, 12.0f, 52.0f, 10.0f, 3.0f);
            g.setColour(juce::Colours::black.withAlpha(0.6f));
            g.drawRoundedRectangle(cx, 12.0f, 52.0f, 10.0f, 3.0f, 0.9f);
        }

        {
            auto badge = juce::Rectangle<float>(210.0f, 9.0f, 460.0f, 23.0f);
            juce::ColourGradient badgeBg(juce::Colour(0xff1e232a), badge.getX(), badge.getY(),
                                         juce::Colour(0xff111418), badge.getX(), badge.getBottom(), false);
            g.setGradientFill(badgeBg);
            g.fillRoundedRectangle(badge, 3.0f);
            g.setColour(juce::Colour(0xff475569));
            g.drawRoundedRectangle(badge, 3.0f, 0.9f);

            g.setColour(juce::Colour(0xffdbe4ee));
            g.setFont(makePluginFont("Arial", 9.8f, juce::Font::bold));
            // 상단 배지
            g.drawText(juce::String::fromUTF8("'68 SUPADUPA REVERB   \xc2\xb7   40W AB763   \xc2\xb7   4x10\" CTS"),
                       badge.toNearestInt(), juce::Justification::centred);
        }

        auto plateOuter = juce::Rectangle<float>(20.0f, 40.0f, static_cast<float>(w - 40), 122.0f);
        g.setColour(juce::Colour(0xff0b0d10));
        g.fillRoundedRectangle(plateOuter.expanded(2.0f), 4.0f);

        juce::ColourGradient plateGrad(juce::Colour(0xffe4e9ef), plateOuter.getX(), plateOuter.getY(),
                                       juce::Colour(0xffbac4cf), plateOuter.getX(), plateOuter.getBottom(), false);
        plateGrad.addColour(0.45, juce::Colour(0xffd2dae2));
        g.setGradientFill(plateGrad);
        g.fillRoundedRectangle(plateOuter, 3.0f);

        {
            juce::Graphics::ScopedSaveState ps(g);
            g.reduceClipRegion(plateOuter.toNearestInt());
            for (int py = static_cast<int>(plateOuter.getY()); py < static_cast<int>(plateOuter.getBottom()); py += 2)
            {
                const uint32_t r = nextRand() >> 24;
                if (r > 150)
                {
                    g.setColour(juce::Colours::white.withAlpha(0.11f));
                    g.drawHorizontalLine(py, plateOuter.getX(), plateOuter.getRight());
                }
                else if (r < 95)
                {
                    g.setColour(juce::Colours::black.withAlpha(0.045f));
                    g.drawHorizontalLine(py, plateOuter.getX(), plateOuter.getRight());
                }
            }
        }

        const juce::Colour sfBlue(0xff0b5ea8);
        auto innerPin = plateOuter.reduced(4.0f, 4.0f);
        g.setColour(sfBlue);
        g.drawRoundedRectangle(innerPin, 2.5f, 1.6f);

        g.drawLine(122.0f, innerPin.getY(), 122.0f, innerPin.getBottom(), 1.4f);
        g.setColour(sfBlue.withAlpha(0.55f));
        g.drawLine(innerPin.getX() + 2.0f, 144.0f, innerPin.getRight() - 2.0f, 144.0f, 1.0f);

        g.setColour(sfBlue);
        g.setFont(makePluginFont("Arial", 8.2f, juce::Font::bold));
        g.drawText("INPUT / MOD", 26, 145, 92, 11, juce::Justification::centred);
        // 페이스플레이트 하단 채널명
        g.drawText(juce::String::fromUTF8("VIBRATO CHANNEL   \xc2\xb7   40W AB763"), 132, 145, 250, 11, juce::Justification::left);

        auto grille = juce::Rectangle<float>(24.0f, 170.0f, static_cast<float>(w - 48), static_cast<float>(h - 170));

        juce::ColourGradient grilleBase(juce::Colour(0xff6b7582), grille.getX(), grille.getY(),
                                        juce::Colour(0xff464f5a), grille.getX(), grille.getBottom(), false);
        g.setGradientFill(grilleBase);
        g.fillRect(grille);

        {
            juce::Graphics::ScopedSaveState gs(g);
            g.reduceClipRegion(grille.toNearestInt());

            const int gx0 = static_cast<int>(grille.getX());
            const int gy0 = static_cast<int>(grille.getY());
            const int gx1 = static_cast<int>(grille.getRight());
            const int gy1 = static_cast<int>(grille.getBottom());

            for (int y = gy0; y < gy1; y += 4)
            {
                g.setColour((y % 8 == 0) ? juce::Colour(0x66dbe4ee) : juce::Colour(0x45151c24));
                g.drawHorizontalLine(y, static_cast<float>(gx0), static_cast<float>(gx1));
                g.setColour((y % 12 == 0) ? juce::Colour(0x302b8bd6) : juce::Colour(0x30eef3f8));
                g.drawHorizontalLine(y + 1, static_cast<float>(gx0), static_cast<float>(gx1));
            }

            for (int x = gx0; x < gx1; x += 5)
            {
                g.setColour((x % 10 == 0) ? juce::Colour(0x5212161c) : juce::Colour(0x42dce4ee));
                g.drawVerticalLine(x, static_cast<float>(gy0), static_cast<float>(gy1));
            }

            juce::ColourGradient topShade(juce::Colours::black.withAlpha(0.72f), 0.0f, grille.getY(),
                                          juce::Colours::transparentBlack, 0.0f, grille.getY() + 26.0f, false);
            g.setGradientFill(topShade);
            g.fillRect(grille.withHeight(28.0f));

            juce::ColourGradient leftShade(juce::Colours::black.withAlpha(0.45f), grille.getX(), 0.0f,
                                           juce::Colours::transparentBlack, grille.getX() + 18.0f, 0.0f, false);
            g.setGradientFill(leftShade);
            g.fillRect(grille.withWidth(20.0f));

            juce::ColourGradient rightShade(juce::Colours::transparentBlack, grille.getRight() - 18.0f, 0.0f,
                                            juce::Colours::black.withAlpha(0.45f), grille.getRight(), 0.0f, false);
            g.setGradientFill(rightShade);
            g.fillRect(grille.withLeft(grille.getRight() - 20.0f));

            {
                juce::Graphics::ScopedSaveState es(g);
                const float ex = 68.0f;
                const float ey = 258.0f;
                g.addTransform(juce::AffineTransform::rotation(-0.21f, ex, ey));

                const bool isFallback = (scriptFontName == "Georgia");
                const int  styleFlags = isFallback ? (juce::Font::bold | juce::Font::italic) : juce::Font::plain;
                const float emblemSize = isFallback ? 42.0f : 56.0f;
                g.setFont(makePluginFont(scriptFontName, emblemSize, styleFlags));

                g.setColour(juce::Colours::black.withAlpha(0.82f));
                g.drawText("Crossfire", static_cast<int>(ex + 4), static_cast<int>(ey - 25 + 4), 240, 58, juce::Justification::left);

                g.setColour(juce::Colour(0xff0f1115));
                for (float dx : { -2.0f, 0.0f, 2.0f })
                {
                    for (float dy : { -2.0f, 0.0f, 2.0f })
                    {
                        if (dx != 0.0f || dy != 0.0f)
                            g.drawText("Crossfire", static_cast<int>(ex + dx), static_cast<int>(ey - 25 + dy), 240, 58, juce::Justification::left);
                    }
                }

                juce::ColourGradient chromeG(juce::Colour(0xffffffff), ex, ey - 22.0f,
                                             juce::Colour(0xff7c8694), ex, ey + 24.0f, false);
                g.setGradientFill(chromeG);
                g.drawText("Crossfire", static_cast<int>(ex), static_cast<int>(ey - 25), 240, 58, juce::Justification::left);
            }

            auto cabPlate = juce::Rectangle<float>(574.0f, 276.0f, 264.0f, 52.0f);
            g.setColour(juce::Colours::black.withAlpha(0.62f));
            g.fillRoundedRectangle(cabPlate.translated(0.0f, 2.5f), 4.5f);
            g.setColour(juce::Colour(0xec111317));
            g.fillRoundedRectangle(cabPlate, 4.5f);
            g.setColour(juce::Colour(0xff475569));
            g.drawRoundedRectangle(cabPlate, 4.5f, 1.1f);

            g.setColour(juce::Colour(0xff334155));
            g.drawLine(690.0f, cabPlate.getY() + 9.0f, 690.0f, cabPlate.getBottom() - 9.0f, 1.0f);

            for (float sx : { cabPlate.getX() + 6.0f, cabPlate.getRight() - 6.0f })
            {
                for (float sy : { cabPlate.getY() + 6.0f, cabPlate.getBottom() - 6.0f })
                {
                    g.setColour(juce::Colour(0xff94a3b8));
                    g.fillEllipse(sx - 2.0f, sy - 2.0f, 4.0f, 4.0f);
                }
            }
        }

        g.setColour(juce::Colour(0xffdde4ec));
        g.drawHorizontalLine(169, 24.0f, static_cast<float>(w - 24));
    }

    VintageBlackfaceSuiteAudioProcessor& audioProcessor;
    VintageKnobLookAndFeel vintageLookAndFeel;
    juce::String scriptFontName;
    juce::Image cachedBackground;
    juce::Rectangle<float> jewelBounds;

    bool  lastRenderedMod       = false;
    bool  lastRenderedCab       = true;
    bool  lastRenderedBypass    = false;
    float lastRenderedTrim      = -999.0f;
    float lastRenderedRoom      = -999.0f;
    int   lastRenderedMeterBand = -1;

    juce::Slider inputTrimSlider, roomSlider;
    juce::Slider volumeSlider, trebleSlider, middleSlider, bassSlider;
    juce::Slider reverbSlider, speedSlider, intensitySlider, masterSlider;

    juce::Label inputTrimLabel, brightLabel, modLabel, roomLabel, cabLabel;
    juce::Label volumeLabel, trebleLabel, middleLabel, bassLabel;
    juce::Label reverbLabel, speedLabel, intensityLabel, masterLabel;

    juce::ToggleButton brightButton, modButton, cabButton;

    using SliderAttachment = juce::AudioProcessorValueTreeState::SliderAttachment;
    using ButtonAttachment = juce::AudioProcessorValueTreeState::ButtonAttachment;

    std::unique_ptr<SliderAttachment> inTrimAttach, roomAttach;
    std::unique_ptr<SliderAttachment> volAttach, trebAttach, midAttach, bassAttach;
    std::unique_ptr<SliderAttachment> revAttach, spdAttach, intAttach, mstAttach;
    std::unique_ptr<ButtonAttachment> brightAttach, modAttach, cabAttach;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(VintageBlackfaceSuiteAudioProcessorEditor)
};

juce::AudioProcessorEditor* VintageBlackfaceSuiteAudioProcessor::createEditor()
{
    return new VintageBlackfaceSuiteAudioProcessorEditor(*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new VintageBlackfaceSuiteAudioProcessor();
}
