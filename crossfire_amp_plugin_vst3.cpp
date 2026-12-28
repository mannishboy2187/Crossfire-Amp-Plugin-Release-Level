#if __has_include(<JuceHeader.h>)
    #include <JuceHeader.h>
#else
    #include <juce_audio_processors/juce_audio_processors.h>
    #include <juce_audio_utils/juce_audio_utils.h>
    #include <juce_dsp/juce_dsp.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

// ==============================================================================
// CROSSFIRE AMP PLUGIN - RAW / GRITTY ANALOG EDITION (v9.4 — COMPLETE SINGLE-FILE)
// Dedicated Flagship: '78 Silverface 70W Ultralinear Super Reverb (4x10" CTS)
//                     + Authentic Cesar Diaz Mod + Phase-Safe True Stereo Room
// ==============================================================================
namespace Compat
{
    inline juce::Font makeFont(float height, bool bold = false)
    {
       #if JUCE_MAJOR_VERSION >= 8
        return juce::Font(juce::FontOptions(height, bold ? juce::Font::bold : juce::Font::plain));
       #else
        return juce::Font(height, bold ? juce::Font::bold : juce::Font::plain);
       #endif
    }

    inline juce::ParameterID makeParamID(const char* id)
    {
       #if JUCE_MAJOR_VERSION >= 7
        return juce::ParameterID { id, 1 };
       #else
        return juce::String(id);
       #endif
    }
} // namespace Compat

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
        double tPrev  = 0.44;
        bool   primed = false;

        void reset() noexcept
        {
            xPrev  = 0.0;
            f1Prev = 0.0;
            tPrev  = 0.44;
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

    // Reference Calibration: 0 dBFS = +12.2 dBu Hi-Z interface (+9.0 dB internal reference)
    constexpr double kHiZInputCalibrationGain = 2.8183829;

    inline double computeMasterGain(double masterDial) noexcept
    {
        return std::pow(std::clamp(masterDial, 0.0, 10.0) / 10.0, 1.35) * 1.12;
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

            sfAtk1  = coeff(9.5);   sfRel1  = coeff(115.0);
            modAtk1 = coeff(16.0);  modRel1 = coeff(210.0);

            b2Atk = coeff(12.0);  b2Rel = coeff(95.0);
            b3Atk = coeff(22.0);  b3Rel = coeff(130.0);
            b4Atk = coeff(38.0);  b4Rel = coeff(180.0);

            const double wRip = 2.0 * kPi * 120.0 / std::max(8000.0, baseFs);
            ripDCos = std::cos(wRip);
            ripDSin = std::sin(wRip);
            reset();
        }

        void reset(bool crossfireMod = false) noexcept
        {
            sag1 = sag2 = sag3 = sag4 = 0.0;
            ripCos = 1.0; ripSin = 0.0; ripRenorm = 0u;
            const double nom = crossfireMod ? 1.10 : 1.04;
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
            const double nominalRail = crossfireMod ? 1.10 : 1.04;

            const double target1 = (crossfireMod ? 0.032 : 0.088) * load;
            const double atk1 = crossfireMod ? modAtk1 : sfAtk1;
            const double rel1 = crossfireMod ? modRel1 : sfRel1;
            sag1 += ((target1 > sag1) ? atk1 : rel1) * (target1 - sag1);

            const double target2 = (crossfireMod ? 0.65 : 0.72) * sag1
                                 + (crossfireMod ? 0.025 : 0.045) * load;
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
            const double ripDepth = (crossfireMod ? 0.0040 : 0.0095) * load;

            b1 = std::max(0.65, nominalRail * (1.0 - sag1) * (1.0 - ripDepth * ripWave));
            b2 = std::max(0.65, nominalRail * (1.0 - sag2) * (1.0 - 0.72 * ripDepth * ripWave));
            b3 = std::max(0.68, nominalRail * (1.0 - sag3));
            b4 = std::max(0.72, nominalRail * v1PulledLift * (1.0 - sag4));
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
    // v9.4: cMiller = 82pF for crisp Strat pick-attack transient preservation
    // --------------------------------------------------------------------------
    class InputGridStopper
    {
    public:
        void prepare(double sampleRate)
        {
            fs = std::max(8000.0, sampleRate);
            constexpr double cMiller = 82e-12;
            const double w34k  = 1.0 / (34000.0  * cMiller);
            const double w100k = 1.0 / (100000.0 * cMiller);
            const double k34   = std::tan(std::min(w34k  / (2.0 * fs), 1.45));
            const double k100  = std::tan(std::min(w100k / (2.0 * fs), 1.45));
            g34k  = k34  / (1.0 + k34);
            g100k = k100 / (1.0 + k100);

            const double kNoise = std::tan(std::min(kPi * 2600.0 / fs, 1.45));
            noiseLpG = kNoise / (1.0 + kNoise);
            const double wHum = 2.0 * kPi * 60.0 / fs;
            humDCos = std::cos(wHum);
            humDSin = std::sin(wHum);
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
    // Exact Closed-Form Analytical ZDF 12AX7 Common-Cathode Triode Stage (v9.4)
    //   - Sharper 12AX7 forward grid-conduction knee (eps = 0.006) for raw grit
    //   - C2-Smooth AdaaLinearKnee plate transfer (glassy clean -> crisp bite)
    //   - Removed heavy-drive Miller LPF rollback so pick attack stays alive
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
                const double fHi = std::clamp(fc * 1.65, fLo, fs * 0.43);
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

            const double kCond = std::clamp(0.62 + 1.65 * gridBlockWeight, 0.45, 1.35);
            if (kCond != cachedGridCond)
            {
                cachedGridCond = kCond;
                constexpr double eps = 0.006;
                const double invOnePlusK = 1.0 / (1.0 + kCond);
                zdfC1   = (1.0 + 0.5 * kCond) * invOnePlusK;
                zdfC2   = (0.5 * kCond) * invOnePlusK;
                zdfKEps = (1.0 + kCond) * eps;
            }

            chargeCoeff    = std::clamp(baseChargeRate * (0.65 + 2.4 * gridBlockWeight), 1.0e-6, 0.25);
            dischargeCoeff = std::clamp(baseDischargeRate, 1.0e-7, 0.05);

            const double newBiasRatio = -std::clamp(asymmetry * 1.35, 0.0, 0.44);
            if (newBiasRatio != cachedBiasRatio)
            {
                cachedBiasRatio = newBiasRatio;
                biasRatio       = newBiasRatio;
                constexpr double kTriodeKnee = 0.28;
                const double absB = std::abs(biasRatio);
                if (absB <= kTriodeKnee)
                {
                    biasOffset   = biasRatio;
                    invSech2Bias = 1.0;
                }
                else
                {
                    const double s  = 1.0 - kTriodeKnee;
                    const double th = std::tanh((absB - kTriodeKnee) / s);
                    biasOffset      = std::copysign(kTriodeKnee + s * th, biasRatio);
                    invSech2Bias    = 1.0 / std::max(0.25, 1.0 - th * th);
                }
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

            const double vDc  = (x - dcLpState) * dcBlockG;
            const double dcLp = vDc + dcLpState;
            dcLpState = dcLp + vDc;
            const double acIn = x - dcLp;

            const double vSh  = (acIn - shelfLpState) * shelfG;
            const double shLp = vSh + shelfLpState;
            shelfLpState = shLp + vSh;
            const double shapedIn = acIn * shelfLowGain + (acIn - shLp) * shelfHighDiff;

            const double vin         = shapedIn * drive;
            const double effHeadroom = plateHeadroom * rail;
            const double vTarget     = vin - (enableBlocking ? gridCapV : 0.0) - cathBiasV * (effHeadroom * 0.09);
            const double vth         = gridThreshold * rail;
            const double u           = vTarget - vth;
            const double vgZero      = zdfC2 * (std::sqrt(vth * vth + zdfKEps) - vth);
            const double vg          = vth + zdfC1 * u - zdfC2 * std::sqrt(u * u + zdfKEps) + vgZero;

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

            constexpr double kTriodeKnee = 0.28;
            const double vNorm         = vg * invPlateHeadroom * invRail;
            const double dynBias       = biasRatio - cathBiasV * 0.09;
            const double dynBiasOffset = AdaaLinearKnee::eval(dynBias, kTriodeKnee, lut);
            const double plateIn       = vNorm + dynBias;
            const double plateOut      = (effHeadroom * invSech2Bias)
                                       * (plateSat.process(plateIn, kTriodeKnee, lut) - dynBiasOffset);

            const double cathTarget = std::clamp(std::max(0.0, vNorm - 0.42) * 0.14, 0.0, 0.10);
            const double cathC      = (cathTarget > cathBiasV) ? cathAtk : cathRel;
            cathBiasV = cathC * cathBiasV + (1.0 - cathC) * cathTarget;

            const double v2 = vNorm * vNorm;
            const double millerTarget = std::clamp((v2 * 0.85) / (1.0 + 0.12 * v2), 0.0, 1.0);
            const double milC         = (millerTarget > millerEnv) ? milAtk : milRel;
            millerEnv = milC * millerEnv + (1.0 - milC) * millerTarget;

            const double dynMillerG = std::clamp(millerG + millerEnv * (millerGHi - millerG), millerG, millerGHi);
            const double vMil       = (plateOut - millerLpState) * dynMillerG;
            const double out        = vMil + millerLpState;
            millerLpState = out + vMil;
            return out;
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
        double biasOffset      = -0.139;
        double invSech2Bias    = 1.020;

        double dcLpState     = 0.0;
        double shelfLpState  = 0.0;
        double millerLpState = 0.0;
        double gridCapV      = 0.0;

        double drive = 1.15;
        AdaaLinearKnee plateSat;
    };

    // --------------------------------------------------------------------------
    // Exact '78 Silverface Passive FMV Tone Stack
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
            updateCoefficients(0.55, 0.50, 0.45, false, true);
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

            const double tExp = crossfireMod ? 1.65 : 1.50;
            const double mExp = 1.00;
            const double bExp = crossfireMod ? 1.85 : 1.65;

            const double t = std::pow(std::clamp(treble, 0.001, 0.999), tExp);
            const double m = std::pow(std::clamp(middle, 0.001, 0.999), mExp);
            const double b = std::pow(std::clamp(bass,   0.001, 0.999), bExp);

            constexpr double Rs = 38000.0;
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
            constexpr double C3 = 0.047e-6;

            const double Rbm = Rb + Rm;
            const double Rt  = R2;

            const double b1 = RL * (C1 * (Rbm + Rt2) + C2 * Rbm + C3 * Rm);
            const double b2 = RL * (C1 * C2 * (R1 * (Rbm + Rt2) + Rbm * Rt)
                                  + C1 * C3 * (R1 * (Rbm + Rt2) + Rb * Rm + Rm * Rt)
                                  + C2 * C3 * (Rb * Rm));
            const double b3 = RL * C1 * C2 * C3 * Rb * (R1 * (Rm + Rt2) + Rm * Rt);

            const double a0 = RL + Rbm + Rt2;
            const double K1 = RL * (Rbm + Rs + Rt) + (Rbm + Rt2) * (Rs + Rt1);
            const double K2 = R1 * a0 + RL * (Rbm + Rs) + (Rbm + Rt2) * Rs + Rt2 * Rbm;
            const double K3 = R1 * a0 + (Rm + Rs) * (RL + Rb + Rt2) + Rm * Rs;
            const double a1 = C1 * K1 + C2 * K2 + C3 * K3;

            const double a2_12 = R1 * K1 + Rt * (RL * (Rbm + Rs) + Rbm * Rs) + Rt1 * Rt2 * (Rbm + Rs);
            const double a2_13 = R1 * K1 + (Rm + Rs) * (RL * Rt + Rb * (RL + Rt1) + Rt1 * Rt2)
                               + Rb * Rm * Rs + Rm * Rs * Rt;
            const double a2_23 = Rb * (R1 * (RL + Rm + Rt2) + (Rm + Rs) * (RL + Rt2) + Rm * Rs);
            const double a2    = C1 * C2 * a2_12 + C1 * C3 * a2_13 + C2 * C3 * a2_23;

            const double a3 = C1 * C2 * C3 * Rb * (R1 * (RL * (Rm + Rs + Rt) + (Rm + Rt2) * (Rs + Rt1))
                                                 + Rt * (RL * (Rm + Rs) + Rm * Rs)
                                                 + Rt1 * Rt2 * (Rm + Rs));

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
    };

    // --------------------------------------------------------------------------
    // Post-Tone-Stack 1M Audio Volume Pot + Authentic 120pF Bright Switch (TPT)
    // --------------------------------------------------------------------------
    class VolumeAndBrightStage
    {
    public:
        void prepare(double sampleRate)
        {
            fs = sampleRate;
            smoothAlpha = timeConstantToAlpha(0.008, fs);
            dirty = true;
            reset();
            setTarget(0.55, false, false, true);
        }

        void reset() noexcept { lpState = 0.0; }
        void sanitize() noexcept { lpState = flushDenormal(lpState); }

        void setTarget(double volumeNorm, bool brightOn,
                       bool crossfireMod, bool snap = false) noexcept
        {
            if (dirty || snap
                || volumeNorm != lastVol || brightOn != lastBright
                || crossfireMod != lastMod)
            {
                dirty      = false;
                lastVol    = volumeNorm;
                lastBright = brightOn;
                lastMod    = crossfireMod;

                const double vClamped = std::clamp(volumeNorm, 0.0, 1.0);
                const double taperExp = crossfireMod ? 1.80 : 1.84;
                const double alpha = 0.03 + 0.97 * std::pow(vClamped, taperExp);

                constexpr double Rp = 1000000.0;
                constexpr double Rs = 50000.0;
                constexpr double Cb = 120e-12;

                const double Rtop = Rp * (1.0 - alpha);
                const double Rbot = Rp * alpha;

                const double gDc  = Rbot / (Rs + Rp);
                const double gInf = Rbot / (Rs + Rbot);

                tDcGain = gDc;

                if (brightOn && Rtop > 1.0)
                {
                    const double wp = (Rs + Rp) / (Rtop * (Rs + Rbot) * Cb);
                    const double k  = std::tan(std::min(wp / (2.0 * fs), 1.45));
                    tLpG        = k / (1.0 + k);
                    tBrightGain = std::max(0.0, gInf - gDc);
                }
                else
                {
                    tLpG        = 0.5;
                    tBrightGain = 0.0;
                }

                if (snap)
                {
                    dcGain     = tDcGain;
                    brightGain = tBrightGain;
                    lpG        = tLpG;
                }
            }
        }

        inline double processSample(double x0) noexcept
        {
            if (!std::isfinite(x0))
                x0 = 0.0;

            dcGain     += smoothAlpha * (tDcGain - dcGain);
            brightGain += smoothAlpha * (tBrightGain - brightGain);
            lpG        += smoothAlpha * (tLpG - lpG);

            const double v     = (x0 - lpState) * lpG;
            const double lpOut = v + lpState;
            lpState            = lpOut + v;

            const double hpOut = x0 - lpOut;
            return x0 * dcGain + hpOut * brightGain;
        }

    private:
        double fs = 192000.0;
        double smoothAlpha = 0.0006;
        bool dirty = true;
        double lastVol = -1.0;
        bool lastBright = false, lastMod = false;

        double dcGain = 0.35, brightGain = 0.0, lpG = 0.5;
        double tDcGain = 0.35, tBrightGain = 0.0, tLpG = 0.5;
        double lpState = 0.0;
    };

    // --------------------------------------------------------------------------
    // Dry Path 3.3M // 10pF Reverb-Mix Shimmer Filter (Runs at OS Rate)
    // --------------------------------------------------------------------------
    class DryReverbShimmer
    {
    public:
        void prepare(double osSampleRate) noexcept
        {
            constexpr double fZero = 1.0 / (2.0 * kPi * 3.3e6 * 10e-12);
            const double kDry = std::tan(std::min(kPi * fZero / std::max(8000.0, osSampleRate), 1.45));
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
            return dryIn + (dryIn - dLp) * 0.24;
        }

    private:
        double dryShelfG  = 0.08;
        double dryLpState = 0.0;
    };

    // --------------------------------------------------------------------------
    // Authentic 1x Base-Rate 64-Stage Dispersive Long-Tank 4AB3C1B Spring Reverb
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

            const double kLpStock = std::tan(std::min(kPi * 3800.0 / fs, 1.45));
            const double kLpMod   = std::tan(std::min(kPi * 4100.0 / fs, 1.45));
            outLpGStock = kLpStock / (1.0 + kLpStock);
            outLpGMod   = kLpMod   / (1.0 + kLpMod);

            calcDripBell(2420.0, 2.1, 2.5);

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
            preHpState = preLpState = outLpState = 0.0;
            dripZ1 = dripZ2 = 0.0;
            driverSat.reset();
            tankActive = false;
        }

        void sanitize() noexcept
        {
            preHpState = flushDenormal(preHpState);
            preLpState = flushDenormal(preLpState);
            outLpState = flushDenormal(outLpState);
            dripZ1     = flushDenormal(dripZ1);
            dripZ2     = flushDenormal(dripZ2);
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

            const float drive = static_cast<float>(
                b3Rail * driverSat.process(filt * 1.45 * invB3Rail + 0.045 * filt * filt, lut) * 0.76);

            float springA = drive + dampLP[0] * 0.875f;
            constexpr float coeffA = 0.67f;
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
            dampLP[0] = outA * 0.78f + dampLP[0] * 0.22f;

            float springB = drive * 0.94f + dampLP[1] * 0.888f;
            constexpr float coeffB = 0.72f;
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
            dampLP[1] = outB * 0.75f + dampLP[1] * 0.25f;

            float bodySum = 0.0f;
            for (size_t i = 2; i < 4; ++i)
            {
                auto& buf = delayBuf[i];
                size_t& idx = delayIdx[i];
                const float delayed = buf[idx];
                dampLP[i] = delayed * 0.72f + dampLP[i] * 0.28f;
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
            const double wetOut = vOut + outLpState;
            outLpState = wetOut + vOut;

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
        double outLpGStock = 0.20, outLpGMod = 0.21, outLpState = 0.0;
        double dripB0 = 1.0, dripB1 = 0.0, dripB2 = 0.0, dripA1 = 0.0, dripA2 = 0.0;
        double dripZ1 = 0.0, dripZ2 = 0.0;

        std::array<std::vector<float>, 4> delayBuf;
        std::array<size_t, 4> delayIdx { 0, 0, 0, 0 };
        std::array<float, 4>  dampLP { 0.0f, 0.0f, 0.0f, 0.0f };
        std::array<float, kDispStages> dispStateA {};
        std::array<float, kDispStages> dispStateB {};
        AdAaSymSat driverSat;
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
    // Ultra Physical '78 Silverface 70W Ultralinear Power Amp Stage (v9.4)
    //   - Tight Fixed-Bias Class-AB1 6L6GC Push-Pull (kAbOverlapSq = 0.032)
    //   - Opened OT HF Leak (18.5 kHz) & breathing NFB for crisp Fender snap
    // --------------------------------------------------------------------------
    class PowerAmpStage
    {
    public:
        struct RailCache
        {
            double ltpPHeadroom, ltpNHeadroom;
            double invLtpP, invLtpN;
            double ltpBiasP, ltpBiasN;
            double pwrSupplyScale, invPwrSupply;
            double otFluxScale, invOtFluxScale;
        };

        void prepare(double sampleRate)
        {
            fs = std::max(16000.0, sampleRate);

            const double kPiHp = std::tan(std::min(kPi * 22.0 / fs, 1.45));
            piGridHpG = kPiHp / (1.0 + kPiHp);

            const double kOtSub  = std::tan(std::min(kPi * 26.0    / fs, 1.45));
            const double kOtCore = std::tan(std::min(kPi * 105.0   / fs, 1.45));
            const double kOtHf   = std::tan(std::min(kPi * 18500.0 / fs, 1.45));
            const double kNfb    = std::tan(std::min(kPi * 19500.0 / fs, 1.45));
            const double kDcOut  = std::tan(std::min(kPi * 8.0     / fs, 1.45));
            const double kUlScr  = std::tan(std::min(kPi * 16000.0 / fs, 1.45));
            otSubHpG = kOtSub  / (1.0 + kOtSub);
            otCoreG  = kOtCore / (1.0 + kOtCore);
            otHfG    = kOtHf   / (1.0 + kOtHf);
            nfbLpG   = kNfb    / (1.0 + kNfb);
            outDcG   = kDcOut  / (1.0 + kDcOut);
            ulScrLpG = kUlScr  / (1.0 + kUlScr);

            jaRateScale = std::clamp(fs / 192000.0, 0.20, 2.0);
            jaLeakCoeff = std::exp(-1.0 / (0.065 * fs));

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
                updateReactiveLoad(crossfireMod);
            }
        }

        void reset() noexcept
        {
            nfbState    = 0.0;
            ulScreenFb  = 0.0;
            piHpState   = 0.0;
            otSubState  = 0.0;
            otCoreState = 0.0;
            otHfState   = 0.0;
            outDcState  = 0.0;
            otPrevH     = 0.0;
            otMirr      = 0.0;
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
            ulScreenFb  = flushDenormal(ulScreenFb);
            piHpState   = flushDenormal(piHpState);
            otSubState  = flushDenormal(otSubState);
            otCoreState = flushDenormal(otCoreState);
            otHfState   = flushDenormal(otHfState);
            outDcState  = flushDenormal(outDcState);
            otPrevH     = flushDenormal(otPrevH);
            otMirr      = flushDenormal(otMirr);
            for (int i = 0; i < 2; ++i)
            {
                rlZ1[i] = flushDenormal(rlZ1[i]);
                rlZ2[i] = flushDenormal(rlZ2[i]);
            }
        }

        static inline RailCache makeRailCache(double b1, double b2, double b3, bool crossfireMod) noexcept
        {
            RailCache rc;
            const double piBase   = crossfireMod ? 1.62 : 1.68;
            const double mismatch = crossfireMod ? 0.0040 : 0.0175;
            rc.ltpPHeadroom   = piBase * (1.0 + mismatch) * b3;
            rc.ltpNHeadroom   = piBase * (1.0 - mismatch) * b3;
            rc.invLtpP        = 1.0 / rc.ltpPHeadroom;
            rc.invLtpN        = 1.0 / rc.ltpNHeadroom;
            rc.ltpBiasP       = (crossfireMod ? 0.016 : 0.022) * b3;
            rc.ltpBiasN       = (crossfireMod ? 0.014 : 0.014) * b3;

            const double ulScale = crossfireMod ? 1.54 : 1.60;
            rc.pwrSupplyScale = ulScale * (0.72 * b1 + 0.28 * b2);
            rc.invPwrSupply   = 1.0 / std::max(0.55, rc.pwrSupplyScale);

            rc.otFluxScale    = (crossfireMod ? 0.44 : 0.36) / std::max(0.55, b1);
            rc.invOtFluxScale = 1.0 / rc.otFluxScale;
            return rc;
        }

        inline double processSample(double x, const RailCache& rc,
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

            // 2. Closed-Loop Global Negative Feedback (v9.4)
            const double nfbBeta = currentMod ? 0.22 : 0.29;

            // 3. Differential 2-Branch 12AT7 Long-Tailed Pair PI (B+3 Coupled)
            const double piDiff = piCoupled - nfbBeta * nfbState;
            const double ltpP = rc.ltpPHeadroom * ltpSatP.process(( piDiff + rc.ltpBiasP) * rc.invLtpP, lut);
            const double ltpN = rc.ltpNHeadroom * ltpSatN.process((-piDiff + rc.ltpBiasN) * rc.invLtpN, lut);
            const double piOut = 0.5 * (ltpP - ltpN);

            // 4. Tight Fixed-Bias Class-AB1 Dual 6L6GC Push-Pull w/ 40% UL Screen Tap
            const double ulLocalBeta   = currentMod ? 0.08 : 0.13;
            const double openLoopDrive = currentMod ? 2.26 : 2.20;
            const double tubeDrive     = (piOut - ulLocalBeta * ulScreenFb) * openLoopDrive;
            const double sc            = tubeDrive * rc.invPwrSupply;

            const double kneeT    = currentMod ? 0.32 : 0.38;
            const double kPosGain = currentMod ? 1.090 : 1.045;
            const double kNegGain = currentMod ? 0.920 : 0.960;

            constexpr double kAbOverlapSq = 0.032;
            constexpr double kIdleHalf    = 0.0894427191;
            const double kBiasDc = AdaaLinearKnee::eval(kIdleHalf * kPosGain, kneeT, lut)
                                 - AdaaLinearKnee::eval(kIdleHalf * kNegGain, kneeT, lut);
            const double rad  = std::sqrt(sc * sc + kAbOverlapSq);
            const double sPos = 0.5 * ( sc + rad);
            const double sNeg = 0.5 * (-sc + rad);

            const double posBranch   = tube6L6Pos.process(sPos * kPosGain, kneeT, lut);
            const double negBranch   = tube6L6Neg.process(sNeg * kNegGain, kneeT, lut);
            const double powerOutRaw = (posBranch - negBranch - kBiasDc) * rc.pwrSupplyScale;

            // TPT-damped 40% Ultralinear screen-tap feedback state
            const double vUl = (powerOutRaw * 0.40 - ulScreenFb) * ulScrLpG;
            const double ulNext = vUl + ulScreenFb;
            ulScreenFb = ulNext + vUl;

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

            const double mAn     = otCoreSat.process(H + 0.16 * otMirr, lut);
            const double dir     = (dH >= 0.0) ? 1.0 : -1.0;
            const double deltaM  = mAn - otMirr;
            const double pinStep = std::min(0.85, std::abs(dH) * 6.5 * jaRateScale + 0.045 / jaRateScale);
            const double dmIrr   = (dir * deltaM > 0.0) ? (deltaM * pinStep) : (deltaM * 0.08 * pinStep);
            otMirr = std::clamp((otMirr + dmIrr) * jaLeakCoeff, -1.35, 1.35);

            const double otWarmLow = (0.72 * mAn + 0.28 * otMirr) * rc.invOtFluxScale;
            const double otCoreOut = otWarmLow + otFluxHigh;

            const double vHf = (otCoreOut - otHfState) * otHfG;
            const double powerOut = vHf + otHfState;
            otHfState = powerOut + vHf;

            // 6. Reactive 4x10" CTS Speaker Impedance Load (stays active in DI mode too!)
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

            // 8. 8 Hz Output DC Blocker + Stock<->Mod loudness match
            const double vDcOut = (loadedOut - outDcState) * outDcG;
            const double dcLp   = vDcOut + outDcState;
            outDcState = dcLp + vDcOut;
            return (loadedOut - dcLp) * modLevelMatch;
        }

    private:
        void updateReactiveLoad(bool crossfireMod) noexcept
        {
            const double resGainDb = crossfireMod ? 1.05 : 1.15;
            const double indGainDb = crossfireMod ? 0.85 : 0.75;
            modLevelMatch = crossfireMod ? 0.74 : 0.92;

            calcRlPeaking(0, 102.0,  2.7, resGainDb);
            calcRlPeaking(1, 2900.0, 1.2, indGainDb);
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
        double jaRateScale = 1.0;
        double jaLeakCoeff = 0.9999;
        bool currentMod = false;
        bool initialized = false;
        double modLevelMatch = 1.0;

        double piGridHpG = 0.00036;
        double piHpState = 0.0;

        double otSubHpG = 0.00042, otSubState = 0.0;
        double otCoreG  = 0.0017,  otCoreState = 0.0;
        double otHfG    = 0.18,    otHfState = 0.0;
        double nfbLpG   = 0.21,    nfbState = 0.0;
        double outDcG   = 0.00013, outDcState = 0.0;
        double ulScrLpG = 0.21,    ulScreenFb = 0.0;
        double otPrevH  = 0.0,     otMirr = 0.0;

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
    // 1x Base-Rate Dynamic 4x10" CTS Open-Back Cabinet & Console Mic Preamp (v9.4)
    //   - Completely bit-bypassed & reset when CAB SIM OFF (for external IRs / NAM DI)
    //   - Raw, woody 4x10" CTS paper-cone bark + 6-tap open-back baffle reflections
    //   - Opened Le (13.5->9.2 kHz) and Post-LPF (10.8 kHz) to eliminate over-smoothing
    // --------------------------------------------------------------------------
    class DynamicSpeakerStage
    {
    public:
        static constexpr int kNumBiquads = 10;
        static constexpr size_t kReflBufSize = 1024;
        static constexpr size_t kReflMask    = kReflBufSize - 1;

        void prepare(double baseFs)
        {
            fs = std::max(8000.0, baseFs);

            // Thermal compression + Duffing <165 Hz split
            thermAtk = timeConstantToAlpha(0.28, fs);
            thermRel = timeConstantToAlpha(0.95, fs);
            const double kLf = std::tan(std::min(kPi * 165.0 / fs, 1.45));
            lfSplitG = kLf / (1.0 + kLf);

            // 10" CTS paper cone breakup band (1.75 .. 3.2 kHz)
            const double kMidHp = std::tan(std::min(kPi * 1750.0 / fs, 1.45));
            const double kMidLp = std::tan(std::min(kPi * 3200.0 / fs, 1.45));
            midHpG = kMidHp / (1.0 + kMidHp);
            midLpG = kMidLp / (1.0 + kMidLp);

            // v9.4 Dynamic Voice-Coil Le Inductance (13.5 kHz open -> 9.2 kHz closed)
            const double kLeHi = std::tan(std::min(kPi * std::min(13500.0, fs * 0.43) / fs, 1.45));
            const double kLeLo = std::tan(std::min(kPi * std::min(9200.0,  fs * 0.40) / fs, 1.45));
            leGOpen   = kLeHi / (1.0 + kLeHi);
            leGClosed = kLeLo / (1.0 + kLeLo);
            excAtk    = timeConstantToAlpha(0.010, fs);
            excRel    = timeConstantToAlpha(0.080, fs);

            // 6-tap open-back baffle & floor diffraction reflections
            const std::array<double, 6> tapMs { 0.42, 0.88, 1.44, 2.18, 4.15, 6.45 };
            for (size_t i = 0; i < 6; ++i)
                reflTaps[i] = std::clamp(tapMs[i] * 0.001 * fs, 1.0, static_cast<double>(kReflBufSize - 2));
            const double kReflLp = std::tan(std::min(kPi * 2900.0 / fs, 1.45));
            reflLpG = kReflLp / (1.0 + kReflLp);

            // Console Transformer Mic Preamp (<145 Hz Iron + 8 Hz DC guard)
            const double kIron = std::tan(std::min(kPi * 145.0 / fs, 1.45));
            ironLpG = kIron / (1.0 + kIron);
            const double kPostDc = std::tan(std::min(kPi * 8.0 / fs, 1.45));
            postDcG = kPostDc / (1.0 + kPostDc);

            // 4x10" Open-Back CTS Alnico Voicing + Studio Console Finishing
            calcHighPass(0, 50.0, 0.7071);        // Subsonic console guard
            calcHighPass(1, 76.0, 0.86);          // 4x10" open-back dipole low rolloff
            calcPeaking (2, 112.0, 1.85,  2.40);  // 4x10" CTS acoustic cabinet punch
            calcPeaking (3, 285.0, 1.25, -0.65);  // Keeps woody 4x10" bark, trims mud
            calcPeaking (4, 620.0, 1.40, -1.90);  // Open-back clarity scoop
            calcPeaking (5, 1950.0, 1.55, 2.35);  // Raw CTS 10" upper-mid bite
            calcPeaking (6, 3350.0, 1.80, 1.65);  // Crisp Strat pick presence
            calcLowPass (7, 5400.0, 0.78);        // Authentic 10" speaker cone rolloff
            calcHighShelf(8, 10200.0, 0.70, 1.05);// Console air sheen
            calcLowPass (9, 10800.0, 0.62);       // v9.4 wide anti-fizz top without dullness

            reset();
        }

        void reset() noexcept
        {
            thermEnv = 0.0;
            excursionEnv = 0.0;
            lfState = midHpState = midLpState = leLpState = 0.0;
            reflLpState = ironLpState = postDcState = 0.0;
            reflWriteIdx = 0;
            reflBuf.fill(0.0);
            coneMidSat.reset();
            ironSat.reset();
            for (int i = 0; i < kNumBiquads; ++i)
                z1[i] = z2[i] = 0.0;
        }

        void sanitize() noexcept
        {
            thermEnv     = flushDenormal(thermEnv);
            excursionEnv = flushDenormal(excursionEnv);
            lfState      = flushDenormal(lfState);
            midHpState   = flushDenormal(midHpState);
            midLpState   = flushDenormal(midLpState);
            leLpState    = flushDenormal(leLpState);
            reflLpState  = flushDenormal(reflLpState);
            ironLpState  = flushDenormal(ironLpState);
            postDcState  = flushDenormal(postDcState);
            for (int i = 0; i < kNumBiquads; ++i)
            {
                z1[i] = flushDenormal(z1[i]);
                z2[i] = flushDenormal(z2[i]);
            }
        }

        inline double processSample(double x, bool crossfireMod,
                                    const AdaaTanhLUT::Entry* lut) noexcept
        {
            if (!std::isfinite(x))
                x = 0.0;

            // 1. Voice-coil thermal compression
            const double energy = x * x;
            thermEnv += ((energy > thermEnv) ? thermAtk : thermRel) * (energy - thermEnv);
            const double compX = x / (1.0 + std::min(0.14, thermEnv * 0.12));

            // 2. Sub-165 Hz Duffing cone-suspension stiffness
            const double vLf = (compX - lfState) * lfSplitG;
            const double lf  = vLf + lfState;
            lfState = lf + vLf;
            const double hf = compX - lf;
            double mech = (lf / (1.0 + 0.055 * lf * lf)) + hf;

            // 3. 10" CTS Paper Cone Breakup ("Cone Cry", v9.4 raw grit)
            const double vMhp = (mech - midHpState) * midHpG;
            const double mHpLp = vMhp + midHpState;
            midHpState = mHpLp + vMhp;
            const double midHi = mech - mHpLp;

            const double vMlp = (midHi - midLpState) * midLpG;
            const double midBand = vMlp + midLpState;
            midLpState = midBand + vMlp;

            const double midDrv  = midBand * 1.05;
            const double midHarm = coneMidSat.process(midDrv + 0.11 * midDrv * midDrv, lut) * (1.0 / 1.05) - midBand;
            mech += midHarm * (crossfireMod ? 0.15 : 0.19);

            // 4. Dynamic Voice-Coil Inductance (Le) HF Rounding (v9.4 open attack)
            const double absX = std::abs(mech);
            excursionEnv += ((absX > excursionEnv) ? excAtk : excRel) * (absX - excursionEnv);
            const double leMod = std::clamp(excursionEnv * 0.22, 0.0, 1.0);
            const double leG = leGOpen + leMod * (leGClosed - leGOpen);
            const double vLe = (mech - leLpState) * leG;
            double spk = vLe + leLpState;
            leLpState = spk + vLe;

            // 5. 4x10" CTS Open-Back Cabinet Frequency Shaping (biquads 0..7)
            for (int i = 0; i < 8; ++i)
            {
                const double y = b0[i] * spk + z1[i];
                z1[i] = b1[i] * spk - a1[i] * y + z2[i];
                z2[i] = b2[i] * spk - a2[i] * y;
                spk = y;
            }

            // 6. 6-Tap Open-Back & Baffle Diffraction Reflections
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

            const double rawRefl = t1 * 0.075 - t2 * 0.048 + t3 * 0.042 + t4 * 0.048 - t5 * 0.032;
            const double vRefl = (rawRefl - reflLpState) * reflLpG;
            const double filtRefl = vRefl + reflLpState;
            reflLpState = filtRefl + vRefl;

            double cabOut = (spk - t0 * 0.045 + filtRefl) * 0.96;

            // 7. Vintage Console Transformer Mic Preamp (<145 Hz Iron + Air + Post LPF + 8 Hz DC)
            const double vIr = (cabOut - ironLpState) * ironLpG;
            const double irLf = vIr + ironLpState;
            ironLpState = irLf + vIr;
            const double irHf = cabOut - irLf;
            const double irSat = ironSat.process(irLf * 1.15 + 0.04 * irLf * irLf, lut) * (1.0 / 1.15);
            double consOut = irSat + irHf;

            for (int i = 8; i < kNumBiquads; ++i)
            {
                const double y = b0[i] * consOut + z1[i];
                z1[i] = b1[i] * consOut - a1[i] * y + z2[i];
                z2[i] = b2[i] * consOut - a2[i] * y;
                consOut = y;
            }

            const double vDc = (consOut - postDcState) * postDcG;
            const double dcLp = vDc + postDcState;
            postDcState = dcLp + vDc;
            return consOut - dcLp;
        }

    private:
        void setBiquad(int idx, double nb0, double nb1, double nb2, double na0, double na1, double na2) noexcept
        {
            const double invA0 = 1.0 / na0;
            b0[idx] = nb0 * invA0;
            b1[idx] = nb1 * invA0;
            b2[idx] = nb2 * invA0;
            a1[idx] = na1 * invA0;
            a2[idx] = na2 * invA0;
        }

        void calcLowPass(int idx, double fc, double Q) noexcept
        {
            if (fc >= fs * 0.45) { setBiquad(idx, 1, 0, 0, 1, 0, 0); return; }
            const double w0 = 2.0 * kPi * fc / fs;
            const double c  = std::cos(w0);
            const double al = std::sin(w0) / (2.0 * Q);
            setBiquad(idx, (1.0 - c) * 0.5, 1.0 - c, (1.0 - c) * 0.5, 1.0 + al, -2.0 * c, 1.0 - al);
        }

        void calcHighPass(int idx, double fc, double Q) noexcept
        {
            if (fc >= fs * 0.45) { setBiquad(idx, 1, 0, 0, 1, 0, 0); return; }
            const double w0 = 2.0 * kPi * fc / fs;
            const double c  = std::cos(w0);
            const double al = std::sin(w0) / (2.0 * Q);
            setBiquad(idx, (1.0 + c) * 0.5, -(1.0 + c), (1.0 + c) * 0.5, 1.0 + al, -2.0 * c, 1.0 - al);
        }

        void calcPeaking(int idx, double fc, double Q, double gainDB) noexcept
        {
            if (fc >= fs * 0.45) { setBiquad(idx, 1, 0, 0, 1, 0, 0); return; }
            const double A  = std::pow(10.0, gainDB / 40.0);
            const double w0 = 2.0 * kPi * fc / fs;
            const double c  = std::cos(w0);
            const double al = std::sin(w0) / (2.0 * Q);
            setBiquad(idx, 1.0 + al * A, -2.0 * c, 1.0 - al * A, 1.0 + al / A, -2.0 * c, 1.0 - al / A);
        }

        void calcHighShelf(int idx, double fc, double Q, double gainDB) noexcept
        {
            if (fc >= fs * 0.45) { setBiquad(idx, 1, 0, 0, 1, 0, 0); return; }
            const double A   = std::pow(10.0, gainDB / 40.0);
            const double w0  = 2.0 * kPi * fc / fs;
            const double c   = std::cos(w0);
            const double al  = std::sin(w0) / (2.0 * Q);
            const double sqA = 2.0 * std::sqrt(A) * al;
            setBiquad(idx,
                      A * ((A + 1.0) + (A - 1.0) * c + sqA),
                      -2.0 * A * ((A - 1.0) + (A + 1.0) * c),
                      A * ((A + 1.0) + (A - 1.0) * c - sqA),
                      (A + 1.0) - (A - 1.0) * c + sqA,
                      2.0 * ((A - 1.0) - (A + 1.0) * c),
                      (A + 1.0) - (A - 1.0) * c - sqA);
        }

        double fs = 48000.0;
        double thermAtk = 0.001, thermRel = 0.0002, thermEnv = 0.0;
        double lfSplitG = 0.01, lfState = 0.0;
        double midHpG = 0.1, midHpState = 0.0;
        double midLpG = 0.2, midLpState = 0.0;
        double leGOpen = 0.5, leGClosed = 0.35, leLpState = 0.0;
        double excAtk = 0.002, excRel = 0.0003, excursionEnv = 0.0;

        std::array<double, kReflBufSize> reflBuf {};
        std::array<double, 6> reflTaps { 20.0, 42.0, 69.0, 104.0, 199.0, 310.0 };
        size_t reflWriteIdx = 0;
        double reflLpG = 0.15, reflLpState = 0.0;

        double ironLpG = 0.01, ironLpState = 0.0;
        double postDcG = 0.001, postDcState = 0.0;

        AdAaSymSat coneMidSat;
        AdAaSymSat ironSat;

        std::array<double, kNumBiquads> b0 {}, b1 {}, b2 {}, a1 {}, a2 {}, z1 {}, z2 {};
    };

    // --------------------------------------------------------------------------
    // Phase-Safe True Stereo Studio Room Ambience (1x Base Rate, Bypassable at 0%)
    // --------------------------------------------------------------------------
    class PhaseSafeStereoRoom
    {
    public:
        void prepare(double baseFs)
        {
            fs = std::max(8000.0, baseFs);
            const std::array<double, 4> msL { 11.3, 17.9, 25.4, 34.7 };
            const std::array<double, 4> msR { 13.1, 19.7, 28.3, 37.9 };
            for (size_t i = 0; i < 4; ++i)
            {
                const size_t lL = std::max<size_t>(16, static_cast<size_t>(std::round(msL[i] * 0.001 * fs)));
                const size_t lR = std::max<size_t>(16, static_cast<size_t>(std::round(msR[i] * 0.001 * fs)));
                bufL[i].assign(lL, 0.0);
                bufR[i].assign(lR, 0.0);
                idxL[i] = idxR[i] = 0;
            }
            const double kLp = std::tan(std::min(kPi * 4200.0 / fs, 1.45));
            dampG = kLp / (1.0 + kLp);
            const double kHp = std::tan(std::min(kPi * 140.0 / fs, 1.45));
            hpG = kHp / (1.0 + kHp);
            mixAlpha = timeConstantToAlpha(0.015, fs);
            reset();
        }

        void reset() noexcept
        {
            for (size_t i = 0; i < 4; ++i)
            {
                std::fill(bufL[i].begin(), bufL[i].end(), 0.0);
                std::fill(bufR[i].begin(), bufR[i].end(), 0.0);
                idxL[i] = idxR[i] = 0;
            }
            lpL = lpR = hpL = hpR = 0.0;
            active = false;
        }

        void sanitize() noexcept
        {
            lpL = flushDenormal(lpL);
            lpR = flushDenormal(lpR);
            hpL = flushDenormal(hpL);
            hpR = flushDenormal(hpR);
        }

        void setTargetMix(double target, bool snap = false) noexcept
        {
            mixTarget = std::clamp(target, 0.0, 1.0);
            if (snap) mixCurrent = mixTarget;
        }

        inline void processSample(double monoIn, double& outL, double& outR) noexcept
        {
            mixCurrent += mixAlpha * (mixTarget - mixCurrent);
            if (mixCurrent <= 1.0e-5 || bufL[0].empty())
            {
                if (active) reset();
                outL = monoIn;
                outR = monoIn;
                return;
            }

            active = true;
            double sumL = 0.0;
            double sumR = 0.0;
            constexpr std::array<double, 4> gains { 0.42, -0.31, 0.24, -0.18 };
            for (size_t i = 0; i < 4; ++i)
            {
                const double dL = bufL[i][idxL[i]];
                const double dR = bufR[i][idxR[i]];
                bufL[i][idxL[i]] = monoIn + dR * 0.22;
                bufR[i][idxR[i]] = monoIn - dL * 0.22;
                if (++idxL[i] >= bufL[i].size()) idxL[i] = 0;
                if (++idxR[i] >= bufR[i].size()) idxR[i] = 0;
                sumL += dL * gains[i];
                sumR += dR * gains[i];
            }

            const double vLpL = (sumL - lpL) * dampG;
            const double yLpL = vLpL + lpL; lpL = yLpL + vLpL;
            const double vHpL = (yLpL - hpL) * hpG;
            const double hLpL = vHpL + hpL; hpL = hLpL + vHpL;
            const double wetL = yLpL - hLpL;

            const double vLpR = (sumR - lpR) * dampG;
            const double yLpR = vLpR + lpR; lpR = yLpR + vLpR;
            const double vHpR = (yLpR - hpR) * hpG;
            const double hLpR = vHpR + hpR; hpR = hLpR + vHpR;
            const double wetR = yLpR - hLpR;

            const double wetAmt = mixCurrent * 0.42;
            outL = monoIn + wetL * wetAmt;
            outR = monoIn + wetR * wetAmt;
        }

    private:
        double fs = 48000.0;
        double mixCurrent = 0.12, mixTarget = 0.12, mixAlpha = 0.0014;
        double dampG = 0.22, hpG = 0.01;
        double lpL = 0.0, lpR = 0.0, hpL = 0.0, hpR = 0.0;
        std::array<std::vector<double>, 4> bufL, bufR;
        std::array<size_t, 4> idxL {}, idxR {};
        bool active = false;
    };
} // namespace VintageAmpDSP

// ==============================================================================
// AUDIO PROCESSOR (Single-Pass Adaptive Oversampling + Lock-Free Telemetry)
// ==============================================================================
class CrossfireAmpAudioProcessor : public juce::AudioProcessor
{
public:
    CrossfireAmpAudioProcessor()
        : AudioProcessor(BusesProperties()
              .withInput("Input",   juce::AudioChannelSet::stereo(), true)
              .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
          apvts(*this, nullptr, "PARAMETERS", createParameterLayout())
    {
        pInTrim    = apvts.getRawParameterValue("inTrim");
        pBright    = apvts.getRawParameterValue("bright");
        pVolume    = apvts.getRawParameterValue("volume");
        pTreble    = apvts.getRawParameterValue("treble");
        pMiddle    = apvts.getRawParameterValue("middle");
        pBass      = apvts.getRawParameterValue("bass");
        pReverb    = apvts.getRawParameterValue("reverb");
        pSpeed     = apvts.getRawParameterValue("speed");
        pIntensity = apvts.getRawParameterValue("intensity");
        pMod       = apvts.getRawParameterValue("mod");
        pCabSim    = apvts.getRawParameterValue("cabSim");
        pRoom      = apvts.getRawParameterValue("room");
        pOutput    = apvts.getRawParameterValue("output");
        pPower     = apvts.getRawParameterValue("power");
    }

    ~CrossfireAmpAudioProcessor() override = default;

    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout()
    {
        std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            Compat::makeParamID("inTrim"), "In Trim",
            juce::NormalisableRange<float>(-12.0f, 12.0f, 0.1f), 0.0f));

        params.push_back(std::make_unique<juce::AudioParameterBool>(
            Compat::makeParamID("bright"), "Bright", false));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            Compat::makeParamID("volume"), "Volume",
            juce::NormalisableRange<float>(0.0f, 10.0f, 0.05f), 5.5f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            Compat::makeParamID("treble"), "Treble",
            juce::NormalisableRange<float>(0.0f, 10.0f, 0.05f), 5.5f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            Compat::makeParamID("middle"), "Middle",
            juce::NormalisableRange<float>(0.0f, 10.0f, 0.05f), 5.0f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            Compat::makeParamID("bass"), "Bass",
            juce::NormalisableRange<float>(0.0f, 10.0f, 0.05f), 4.5f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            Compat::makeParamID("reverb"), "Reverb",
            juce::NormalisableRange<float>(0.0f, 10.0f, 0.05f), 2.5f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            Compat::makeParamID("speed"), "Speed",
            juce::NormalisableRange<float>(1.0f, 10.0f, 0.05f), 4.5f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            Compat::makeParamID("intensity"), "Intensity",
            juce::NormalisableRange<float>(0.0f, 10.0f, 0.05f), 0.0f));

        params.push_back(std::make_unique<juce::AudioParameterBool>(
            Compat::makeParamID("mod"), "Diaz Mod", false));

        params.push_back(std::make_unique<juce::AudioParameterBool>(
            Compat::makeParamID("cabSim"), "Cab Sim", true));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            Compat::makeParamID("room"), "Room",
            juce::NormalisableRange<float>(0.0f, 100.0f, 1.0f), 12.0f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            Compat::makeParamID("output"), "Output",
            juce::NormalisableRange<float>(0.0f, 10.0f, 0.05f), 6.0f));

        params.push_back(std::make_unique<juce::AudioParameterBool>(
            Compat::makeParamID("power"), "Power", true));

        return { params.begin(), params.end() };
    }

    const juce::String getName() const override { return JucePlugin_Name; }
    bool acceptsMidi() const override  { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 1.5; }

    int getNumPrograms() override    { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}

    bool isBusesLayoutSupported(const BusesLayout& layouts) const override
    {
        const auto mainOut = layouts.getMainOutputChannelSet();
        const auto mainIn  = layouts.getMainInputChannelSet();
        if (mainOut != juce::AudioChannelSet::mono() && mainOut != juce::AudioChannelSet::stereo())
            return false;
        if (mainIn != juce::AudioChannelSet::mono() && mainIn != juce::AudioChannelSet::stereo())
            return false;
        return true;
    }

    void prepareToPlay(double sampleRate, int samplesPerBlock) override
    {
        baseFs = std::max(8000.0, sampleRate);
        preparedMaxBlockSize = std::max(2048, samplesPerBlock);

        // Adaptive single-pass oversampling targeting ~176.4 / 192 kHz
        if (baseFs <= 60000.0)       osStages = 2; // 4x
        else if (baseFs <= 120000.0) osStages = 1; // 2x
        else                         osStages = 0; // 1x

        osFactor = 1 << osStages;
        osFs = baseFs * static_cast<double>(osFactor);

        if (osStages > 0)
        {
            oversampler = std::make_unique<juce::dsp::Oversampling<double>>(
                1, static_cast<size_t>(osStages),
                juce::dsp::Oversampling<double>::filterHalfBandPolyphaseIIR, true);
            oversampler->initProcessing(static_cast<size_t>(preparedMaxBlockSize));
            oversampler->reset();
            setLatencySamples(static_cast<int>(std::round(oversampler->getLatencyInSamples())));
        }
        else
        {
            oversampler.reset();
            setLatencySamples(0);
        }

        monoWorkBuffer.setSize(1, preparedMaxBlockSize, false, true, true);
        reverbWetBuffer.assign(static_cast<size_t>(preparedMaxBlockSize), 0.0);

        // Prepare DSP blocks
        bPlusLadder.prepare(baseFs);
        inputStopper.prepare(osFs);
        v2aPreamp.prepare(osFs);
        toneStack.prepare(osFs);
        volBright.prepare(osFs);
        v2bRecovery.prepare(osFs);
        dryShimmer.prepare(osFs);
        springReverb.prepare(baseFs);
        v4bReverbRecovery.prepare(osFs);
        optoTremolo.prepare(osFs);
        powerAmp.prepare(osFs);
        speakerStage.prepare(baseFs);
        stereoRoom.prepare(baseFs);

        inTrimSmoothed.reset(baseFs, 0.015);
        outGainSmoothed.reset(baseFs, 0.015);
        powerFadeSmoothed.reset(baseFs, 0.012);

        const bool modOn = pMod->load() > 0.5f;
        const bool pwrOn = pPower->load() > 0.5f;
        inTrimSmoothed.setCurrentAndTargetValue(
            std::pow(10.0, static_cast<double>(pInTrim->load()) / 20.0) * VintageAmpDSP::kHiZInputCalibrationGain);
        outGainSmoothed.setCurrentAndTargetValue(
            VintageAmpDSP::computeMasterGain(static_cast<double>(pOutput->load())));
        powerFadeSmoothed.setCurrentAndTargetValue(pwrOn ? 1.0 : 0.0);

        applyModCascade(modOn);
        powerAmp.setConfiguration(modOn);
        toneStack.updateCoefficients(
            static_cast<double>(pTreble->load()) * 0.1,
            static_cast<double>(pMiddle->load()) * 0.1,
            static_cast<double>(pBass->load())   * 0.1, modOn, true);
        volBright.setTarget(
            static_cast<double>(pVolume->load()) * 0.1,
            pBright->load() > 0.5f, modOn, true);
        springReverb.setTargetMix(static_cast<double>(pReverb->load()) * 0.1, true);
        stereoRoom.setTargetMix(static_cast<double>(pRoom->load()) * 0.01, true);

        lastModApplied = modOn;
        wasCabActive   = (pCabSim->load() > 0.5f);
        wasPowerOff    = !pwrOn;
        prevRevWet     = 0.0;
        inputPeakAtomic.store(0.0f, std::memory_order_relaxed);
    }

    void releaseResources() override {}

    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) override
    {
        juce::ScopedNoDenormals noDenormals;
        (void)midiMessages;

        const int totalIn  = getTotalNumInputChannels();
        const int totalOut = getTotalNumOutputChannels();
        const int numSamples = buffer.getNumSamples();

        for (int ch = 2; ch < totalOut; ++ch)
            buffer.clear(ch, 0, numSamples);

        if (numSamples <= 0 || totalOut <= 0)
            return;

        const bool  powerOn   = pPower->load()  > 0.5f;
        const bool  modOn     = pMod->load()    > 0.5f;
        const bool  brightOn  = pBright->load() > 0.5f;
        const bool  cabSimOn  = pCabSim->load() > 0.5f;
        const double inTrimDb = static_cast<double>(pInTrim->load());
        const double volNorm  = static_cast<double>(pVolume->load()) * 0.1;
        const double trebNorm = static_cast<double>(pTreble->load()) * 0.1;
        const double midNorm  = static_cast<double>(pMiddle->load()) * 0.1;
        const double bassNorm = static_cast<double>(pBass->load())   * 0.1;
        const double revNorm  = static_cast<double>(pReverb->load()) * 0.1;
        const double spdDial  = static_cast<double>(pSpeed->load());
        const double intNorm  = static_cast<double>(pIntensity->load()) * 0.1;
        const double roomNorm = static_cast<double>(pRoom->load()) * 0.01;
        const double outDial  = static_cast<double>(pOutput->load());

        powerFadeSmoothed.setTargetValue(powerOn ? 1.0 : 0.0);

        // True zero-CPU idle skip when powered off and fade completed
        if (!powerOn && !powerFadeSmoothed.isSmoothing() && powerFadeSmoothed.getCurrentValue() < 1.0e-5)
        {
            if (!wasPowerOff)
            {
                resetAllDsp(modOn);
                wasPowerOff = true;
            }
            for (int ch = 0; ch < std::min(2, totalOut); ++ch)
                buffer.clear(ch, 0, numSamples);
            inputPeakAtomic.store(0.0f, std::memory_order_relaxed);
            return;
        }
        wasPowerOff = false;

        if (modOn != lastModApplied)
        {
            applyModCascade(modOn);
            powerAmp.setConfiguration(modOn);
            lastModApplied = modOn;
        }

        const double trimLinear = std::pow(10.0, inTrimDb / 20.0);
        inTrimSmoothed.setTargetValue(trimLinear * VintageAmpDSP::kHiZInputCalibrationGain);
        outGainSmoothed.setTargetValue(VintageAmpDSP::computeMasterGain(outDial));

        toneStack.updateCoefficients(trebNorm, midNorm, bassNorm, modOn, false);
        volBright.setTarget(volNorm, brightOn, modOn, false);
        springReverb.setTargetMix(revNorm, false);
        const double tremHz = 1.4 + 0.72 * std::pow(std::clamp((spdDial - 1.0) / 9.0, 0.0, 1.0), 1.35) * 8.6;
        optoTremolo.setSpeed(tremHz);
        stereoRoom.setTargetMix(cabSimOn ? roomNorm : 0.0, false);

        const auto* lut = VintageAmpDSP::AdaaTanhLUT::getTable();
        float blockPeakIn = 0.0f;

        // Chunk loop guarantees safety even if host sends a block > preparedMaxBlockSize
        int offset = 0;
        while (offset < numSamples)
        {
            const int chunk = std::min(preparedMaxBlockSize, numSamples - offset);
            double* workPtr = monoWorkBuffer.getWritePointer(0);

            const float* inL = (totalIn >= 1) ? buffer.getReadPointer(0, offset) : nullptr;
            const float* inR = (totalIn >= 2) ? buffer.getReadPointer(1, offset) : nullptr;

            // 1. Gather mono input, measure pre-calibration trimmed peak for LED, apply +9 dB ref calibration
            for (int i = 0; i < chunk; ++i)
            {
                double x = 0.0;
                if (inL != nullptr && inR != nullptr)
                    x = 0.5 * (static_cast<double>(inL[i]) + static_cast<double>(inR[i]));
                else if (inL != nullptr)
                    x = static_cast<double>(inL[i]);

                if (!std::isfinite(x))
                    x = 0.0;

                const float trimmedAbs = static_cast<float>(std::abs(x * trimLinear));
                if (trimmedAbs > blockPeakIn)
                    blockPeakIn = trimmedAbs;

                workPtr[i] = x * inTrimSmoothed.getNextValue();
            }

            // 2. Single-Pass Oversampled Amp Core (Preamp -> 1x Parallel Reverb -> Tremolo -> 6L6GC UL Power)
            if (oversampler != nullptr)
            {
                juce::dsp::AudioBlock<double> baseBlock(monoWorkBuffer);
                auto subBlock = baseBlock.getSubBlock(0, static_cast<size_t>(chunk));
                auto osBlock  = oversampler->processSamplesUp(subBlock);
                processAmpCoreOS(osBlock.getChannelPointer(0), chunk, modOn, intNorm, lut);
                oversampler->processSamplesDown(subBlock);
            }
            else
            {
                processAmpCoreOS(workPtr, chunk, modOn, intNorm, lut);
            }

            // 3. 1x Base-Rate 4x10" CTS Cab Sim (bit-bypassed when OFF) + Stereo Room + Output
            float* outL = buffer.getWritePointer(0, offset);
            float* outR = (totalOut >= 2) ? buffer.getWritePointer(1, offset) : nullptr;

            if (!cabSimOn && wasCabActive)
            {
                speakerStage.reset();
                stereoRoom.reset();
                wasCabActive = false;
            }
            else if (cabSimOn)
            {
                wasCabActive = true;
            }

            for (int i = 0; i < chunk; ++i)
            {
                double sig = workPtr[i];
                if (cabSimOn)
                    sig = speakerStage.processSample(sig, modOn, lut);

                const double outGain = outGainSmoothed.getNextValue() * powerFadeSmoothed.getNextValue();

                if (outR != nullptr)
                {
                    double l = sig;
                    double r = sig;
                    if (cabSimOn)
                        stereoRoom.processSample(sig, l, r);

                    outL[i] = static_cast<float>(VintageAmpDSP::transparentCeiling(l * outGain));
                    outR[i] = static_cast<float>(VintageAmpDSP::transparentCeiling(r * outGain));
                }
                else
                {
                    outL[i] = static_cast<float>(VintageAmpDSP::transparentCeiling(sig * outGain));
                }
            }

            offset += chunk;
        }

        // End-of-block denormal hygiene
        bPlusLadder.sanitize();
        inputStopper.sanitize();
        v2aPreamp.sanitize();
        toneStack.sanitize();
        volBright.sanitize();
        v2bRecovery.sanitize();
        dryShimmer.sanitize();
        springReverb.sanitize();
        v4bReverbRecovery.sanitize();
        optoTremolo.sanitize();
        powerAmp.sanitize();
        if (wasCabActive)
        {
            speakerStage.sanitize();
            stereoRoom.sanitize();
        }

        // Smooth peak hold for UI input LED (Green / Yellow / Red hot-push at -12 dBFS)
        const float prevPeak = inputPeakAtomic.load(std::memory_order_relaxed);
        const float smoothedPeak = (blockPeakIn > prevPeak) ? blockPeakIn : (prevPeak * 0.82f + blockPeakIn * 0.18f);
        inputPeakAtomic.store(smoothedPeak, std::memory_order_relaxed);
    }

    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;

    void getStateInformation(juce::MemoryBlock& destData) override
    {
        auto state = apvts.copyState();
        std::unique_ptr<juce::XmlElement> xml(state.createXml());
        copyXmlToBinary(*xml, destData);
    }

    void setStateInformation(const void* data, int sizeInBytes) override
    {
        std::unique_ptr<juce::XmlElement> xmlState(getXmlFromBinary(data, sizeInBytes));
        if (xmlState != nullptr && xmlState->hasTagName(apvts.state.getType()))
            apvts.replaceState(juce::ValueTree::fromXml(*xmlState));
    }

    juce::AudioProcessorValueTreeState apvts;
    std::atomic<float> inputPeakAtomic { 0.0f };

private:
    void applyModCascade(bool crossfireMod) noexcept
    {
        if (crossfireMod)
        {
            // '78 SupaDupa Authentic Cesar Diaz Mod (v9.4 Raw/Gritty Bite Cascade)
            v2aPreamp.setCathodeShelf(2.36, 0.92, 1.00);
            v2aPreamp.setMillerCutoff(22000.0);
            v2aPreamp.setHeadroom(2.40, 1.28, false);
            v2aPreamp.setParameters(1.18, 0.17, 0.13);

            v2bRecovery.setCathodeShelf(86.7, 0.68, 1.14);
            v2bRecovery.setMillerCutoff(21000.0);
            v2bRecovery.setHeadroom(1.68, 0.92, true);
            v2bRecovery.setParameters(2.22, 0.28, 0.14);

            v4bReverbRecovery.setCathodeShelf(4.24, 0.90, 1.00);
            v4bReverbRecovery.setMillerCutoff(20000.0);
            v4bReverbRecovery.setHeadroom(1.86, 1.06, true);
            v4bReverbRecovery.setParameters(1.62, 0.24, 0.11);
        }
        else
        {
            // '78 Silverface 70W Ultralinear Stock (v9.4 Raw/Gritty Bite Cascade)
            v2aPreamp.setCathodeShelf(4.24, 0.92, 1.00);
            v2aPreamp.setMillerCutoff(25000.0);
            v2aPreamp.setHeadroom(2.65, 1.48, false);
            v2aPreamp.setParameters(1.16, 0.14, 0.11);

            v2bRecovery.setCathodeShelf(4.24, 0.88, 1.00);
            v2bRecovery.setMillerCutoff(23500.0);
            v2bRecovery.setHeadroom(1.66, 0.94, true);
            v2bRecovery.setParameters(2.14, 0.25, 0.12);

            v4bReverbRecovery.setCathodeShelf(4.24, 0.90, 1.00);
            v4bReverbRecovery.setMillerCutoff(22500.0);
            v4bReverbRecovery.setHeadroom(1.80, 1.06, true);
            v4bReverbRecovery.setParameters(1.60, 0.22, 0.10);
        }
    }

    void resetAllDsp(bool modOn) noexcept
    {
        if (oversampler != nullptr) oversampler->reset();
        bPlusLadder.reset(modOn);
        inputStopper.reset();
        v2aPreamp.reset();
        toneStack.reset();
        volBright.reset();
        v2bRecovery.reset();
        dryShimmer.reset();
        springReverb.reset();
        v4bReverbRecovery.reset();
        optoTremolo.reset();
        powerAmp.reset();
        speakerStage.reset();
        stereoRoom.reset();
        prevRevWet = 0.0;
    }

    void processAmpCoreOS(double* osData, int baseSamples,
                          bool modOn, double tremIntensity,
                          const VintageAmpDSP::AdaaTanhLUT::Entry* lut) noexcept
    {
        const double invOsFactor = 1.0 / static_cast<double>(osFactor);
        const bool reverbBypassed = springReverb.isIdle();

        for (int n = 0; n < baseSamples; ++n)
        {
            const double b1 = bPlusLadder.b1;
            const double b2 = bPlusLadder.b2;
            const double b3 = bPlusLadder.b3;
            const double b4 = bPlusLadder.b4;
            const double invB3 = 1.0 / b3;
            const double invB4 = 1.0 / b4;
            const auto railCache = VintageAmpDSP::PowerAmpStage::makeRailCache(b1, b2, b3, modOn);

            double revSendAcc = 0.0;
            double currentAcc = 0.0;
            const int baseIdx = n * osFactor;

            // Compute 1x wet reverb sample for linear interpolation across this OS frame
            const double nextRevWet = reverbBypassed ? 0.0 : reverbWetBuffer[static_cast<size_t>(n)];
            const double wetDelta   = (nextRevWet - prevRevWet) * invOsFactor;

            for (int k = 0; k < osFactor; ++k)
            {
                const int idx = baseIdx + k;
                double s = inputStopper.processSample(osData[idx], modOn);

                // V2A -> '78 Silverface Passive FMV Tone Stack -> Volume/Bright -> V2B
                s = v2aPreamp.processSample(s, b4, invB4, lut);
                s = toneStack.processSample(s);
                s = volBright.processSample(s);
                s = v2bRecovery.processSample(s, b4, invB4, lut);

                // Tap send for 1x parallel long-tank spring reverb
                revSendAcc += s;

                // 3.3M // 10pF Dry Shimmer + Interpolated Wet Spring Return -> V4B Recovery
                const double dryPath = dryShimmer.processSample(s);
                const double wetPath = reverbBypassed ? 0.0 : (prevRevWet + wetDelta * static_cast<double>(k + 1));
                s = v4bReverbRecovery.processSample(dryPath + wetPath, b3, invB3, lut);

                // Opto "Roach" Tremolo (auto-bypassed with +9% Diaz lift when MOD ON)
                s = optoTremolo.processSample(s, tremIntensity, modOn);

                // 70W Ultralinear 6L6GC Push-Pull Power Stage + Schumacher OT + Reactive Load
                osData[idx] = powerAmp.processSample(s, railCache, lut, currentAcc);
            }

            // Advance 1x spring reverb tank for the NEXT base sample (1-sample parallel latency, zero double-OS!)
            if (!reverbBypassed)
            {
                prevRevWet = nextRevWet;
                const double send1x = revSendAcc * invOsFactor;
                const double nextWetOut = springReverb.processWetOnly(send1x, modOn, b3, invB3, lut);
                if (n + 1 < baseSamples)
                    reverbWetBuffer[static_cast<size_t>(n + 1)] = nextWetOut;
                else
                    reverbWetBuffer[0] = nextWetOut;
            }
            else
            {
                prevRevWet = 0.0;
                reverbWetBuffer[0] = 0.0;
            }

            // Step 1x Multi-Stage B+1..B+4 Sag & 120/240Hz Ripple Ladder
            const double avgCurrent = (currentAcc * invOsFactor) * 0.42;
            bPlusLadder.step(avgCurrent, modOn);
        }
    }

    double baseFs = 48000.0;
    double osFs   = 192000.0;
    int osStages  = 2;
    int osFactor  = 4;
    int preparedMaxBlockSize = 2048;

    std::unique_ptr<juce::dsp::Oversampling<double>> oversampler;
    juce::AudioBuffer<double> monoWorkBuffer;
    std::vector<double> reverbWetBuffer;
    double prevRevWet = 0.0;

    VintageAmpDSP::MultiStageBPlusLadder    bPlusLadder;
    VintageAmpDSP::InputGridStopper         inputStopper;
    VintageAmpDSP::TriodeStageZDF           v2aPreamp;
    VintageAmpDSP::Silverface78ToneStack    toneStack;
    VintageAmpDSP::VolumeAndBrightStage     volBright;
    VintageAmpDSP::TriodeStageZDF           v2bRecovery;
    VintageAmpDSP::DryReverbShimmer         dryShimmer;
    VintageAmpDSP::DispersiveSpringReverb1x springReverb;
    VintageAmpDSP::TriodeStageZDF           v4bReverbRecovery;
    VintageAmpDSP::OptoTremolo              optoTremolo;
    VintageAmpDSP::PowerAmpStage            powerAmp;
    VintageAmpDSP::DynamicSpeakerStage      speakerStage;
    VintageAmpDSP::PhaseSafeStereoRoom      stereoRoom;

    juce::SmoothedValue<double> inTrimSmoothed;
    juce::SmoothedValue<double> outGainSmoothed;
    juce::SmoothedValue<double> powerFadeSmoothed;

    std::atomic<float>* pInTrim    = nullptr;
    std::atomic<float>* pBright    = nullptr;
    std::atomic<float>* pVolume    = nullptr;
    std::atomic<float>* pTreble    = nullptr;
    std::atomic<float>* pMiddle    = nullptr;
    std::atomic<float>* pBass      = nullptr;
    std::atomic<float>* pReverb    = nullptr;
    std::atomic<float>* pSpeed     = nullptr;
    std::atomic<float>* pIntensity = nullptr;
    std::atomic<float>* pMod       = nullptr;
    std::atomic<float>* pCabSim    = nullptr;
    std::atomic<float>* pRoom      = nullptr;
    std::atomic<float>* pOutput    = nullptr;
    std::atomic<float>* pPower     = nullptr;

    bool lastModApplied = false;
    bool wasCabActive   = true;
    bool wasPowerOff    = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(CrossfireAmpAudioProcessor)
};

// ==============================================================================
// VINTAGE '78 SILVERFACE LOOK & FEEL (Skirted Black Knobs + Chrome Toggles)
// ==============================================================================
class CrossfireLookAndFeel : public juce::LookAndFeel_V4
{
public:
    void drawRotarySlider(juce::Graphics& g, int x, int y, int width, int height,
                          float sliderPos, float rotaryStartAngle, float rotaryEndAngle,
                          juce::Slider& slider) override
    {
        const bool isMini = (width <= 54);
        const auto bounds = juce::Rectangle<float>(static_cast<float>(x), static_cast<float>(y),
                                                   static_cast<float>(width), static_cast<float>(height)).reduced(2.0f);
        const float radius = std::min(bounds.getWidth(), bounds.getHeight()) * 0.5f;
        const float cx = bounds.getCentreX();
        const float cy = bounds.getCentreY();
        const float angle = rotaryStartAngle + sliderPos * (rotaryEndAngle - rotaryStartAngle);

        // Subtle outer dial ticks
        const int numTicks = isMini ? 9 : 11;
        for (int i = 0; i < numTicks; ++i)
        {
            const float frac = static_cast<float>(i) / static_cast<float>(numTicks - 1);
            const float a = rotaryStartAngle + frac * (rotaryEndAngle - rotaryStartAngle);
            const float dx = std::sin(a);
            const float dy = -std::cos(a);
            const bool major = (i == 0 || i == numTicks - 1 || i == numTicks / 2);
            const float r0 = radius * 0.85f;
            const float r1 = radius * (major ? 1.00f : 0.94f);
            g.setColour(isMini ? juce::Colour(0xff94a3b8).withAlpha(major ? 0.85f : 0.45f)
                               : juce::Colour(0xff1e3a5f).withAlpha(major ? 0.85f : 0.50f));
            g.drawLine(cx + dx * r0, cy + dy * r0, cx + dx * r1, cy + dy * r1, major ? 1.4f : 0.9f);
        }

        const float knobR = radius * 0.78f;

        // Cast shadow
        g.setColour(juce::Colours::black.withAlpha(0.38f));
        g.fillEllipse(cx - knobR + 1.5f, cy - knobR + 2.5f, knobR * 2.0f, knobR * 2.0f);

        // Black skirted body
        juce::ColourGradient bodyGrad(juce::Colour(0xff2c313a), cx - knobR, cy - knobR,
                                      juce::Colour(0xff0b0d11), cx + knobR, cy + knobR, false);
        g.setGradientFill(bodyGrad);
        g.fillEllipse(cx - knobR, cy - knobR, knobR * 2.0f, knobR * 2.0f);
        g.setColour(juce::Colour(0xff475569).withAlpha(0.7f));
        g.drawEllipse(cx - knobR, cy - knobR, knobR * 2.0f, knobR * 2.0f, 1.0f);

        // Silver-aluminum spun center cap (Silverface style)
        const float capR = knobR * (isMini ? 0.64f : 0.58f);
        juce::ColourGradient capGrad(juce::Colour(0xfff1f5f9), cx - capR, cy - capR,
                                     juce::Colour(0xff64748b), cx + capR, cy + capR, false);
        g.setGradientFill(capGrad);
        g.fillEllipse(cx - capR, cy - capR, capR * 2.0f, capR * 2.0f);

        // Crisp white pointer line
        const float pLen0 = capR * 0.35f;
        const float pLen1 = knobR * 0.92f;
        const float px = std::sin(angle);
        const float py = -std::cos(angle);
        g.setColour(slider.isEnabled() ? juce::Colour(0xfff8fafc) : juce::Colour(0xff64748b));
        g.drawLine(cx + px * pLen0, cy + py * pLen0, cx + px * pLen1, cy + py * pLen1, isMini ? 2.0f : 2.5f);
    }

    void drawToggleButton(juce::Graphics& g, juce::ToggleButton& button,
                          bool isHighlighted, bool isDown) override
    {
        (void)isDown;
        const auto r = button.getLocalBounds().toFloat().reduced(2.0f);
        const bool on = button.getToggleState();
        const bool isDarkBar = (button.getComponentID() == "darkToggle");

        const juce::Colour bgOff = isDarkBar ? juce::Colour(0xff1e242d) : juce::Colour(0xffcbd5e1);
        const juce::Colour bgOn  = (button.getComponentID() == "modToggle")
                                     ? juce::Colour(0xffb45309)
                                     : juce::Colour(0xff0284c7);

        g.setColour(on ? bgOn : bgOff);
        g.fillRoundedRectangle(r, 5.0f);

        g.setColour(isHighlighted ? juce::Colours::white.withAlpha(0.75f)
                                  : (isDarkBar ? juce::Colour(0xff475569) : juce::Colour(0xff334155)));
        g.drawRoundedRectangle(r, 5.0f, 1.2f);

        // Status LED dot on the left
        const float ledR = 3.5f;
        const float ledX = r.getX() + 10.0f;
        const float ledY = r.getCentreY();
        g.setColour(on ? juce::Colour(0xfffef08a) : juce::Colour(0xff334155));
        g.fillEllipse(ledX - ledR, ledY - ledR, ledR * 2.0f, ledR * 2.0f);

        g.setColour(on ? juce::Colours::white : (isDarkBar ? juce::Colour(0xffcbd5e1) : juce::Colour(0xff0f172a)));
        g.setFont(Compat::makeFont(10.5f, true));
        auto textArea = r.withTrimmedLeft(16.0f);
        g.drawText(button.getButtonText(), textArea, juce::Justification::centred, false);
    }
};

// ==============================================================================
// AUDIO PROCESSOR EDITOR ('78 Silverface Faceplate + Studio Utility Strip)
// ==============================================================================
class CrossfireAmpAudioProcessorEditor : public juce::AudioProcessorEditor,
                                         private juce::Timer
{
public:
    explicit CrossfireAmpAudioProcessorEditor(CrossfireAmpAudioProcessor& p)
        : AudioProcessorEditor(&p), processor(p)
    {
        setLookAndFeel(&lnf);

        auto setupKnob = [this](juce::Slider& s, juce::Label& l, const juce::String& name,
                                double defaultVal, const juce::Colour& textCol)
        {
            s.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
            s.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
            s.setDoubleClickReturnValue(true, defaultVal);
            s.setPopupDisplayEnabled(true, false, this);
            addAndMakeVisible(s);

            l.setText(name, juce::dontSendNotification);
            l.setFont(Compat::makeFont(10.5f, true));
            l.setJustificationType(juce::Justification::centred);
            l.setColour(juce::Label::textColourId, textCol);
            addAndMakeVisible(l);
        };

        const juce::Colour sfInk(0xff0f2942);
        const juce::Colour barInk(0xffcbd5e1);

        setupKnob(volumeSlider,    volumeLabel,    "VOLUME",    5.5, sfInk);
        setupKnob(trebleSlider,    trebleLabel,    "TREBLE",    5.5, sfInk);
        setupKnob(middleSlider,    middleLabel,    "MIDDLE",    5.0, sfInk);
        setupKnob(bassSlider,      bassLabel,      "BASS",      4.5, sfInk);
        setupKnob(reverbSlider,    reverbLabel,    "REVERB",    2.5, sfInk);
        setupKnob(speedSlider,     speedLabel,     "SPEED",     4.5, sfInk);
        setupKnob(intensitySlider, intensityLabel, "INTENSITY", 0.0, sfInk);

        setupKnob(inTrimSlider, inTrimLabel, "IN TRIM", 0.0,  barInk);
        setupKnob(roomSlider,   roomLabel,   "ROOM",    12.0, barInk);
        setupKnob(outputSlider, outputLabel, "OUTPUT",  6.0,  barInk);

        inTrimSlider.setTextValueSuffix(" dB");
        roomSlider.setTextValueSuffix("%");

        auto setupToggle = [this](juce::ToggleButton& b, const juce::String& text, const juce::String& compId)
        {
            b.setButtonText(text);
            b.setComponentID(compId);
            addAndMakeVisible(b);
        };

        setupToggle(brightButton, "BRIGHT",   "sfToggle");
        setupToggle(modButton,    "DIAZ MOD", "modToggle");
        setupToggle(powerButton,  "POWER",    "darkToggle");
        setupToggle(cabSimButton, "CAB SIM",  "darkToggle");

        // Create APVTS attachments AFTER widgets
        attInTrim    = std::make_unique<SliderAtt>(processor.apvts, "inTrim",    inTrimSlider);
        attVolume    = std::make_unique<SliderAtt>(processor.apvts, "volume",    volumeSlider);
        attTreble    = std::make_unique<SliderAtt>(processor.apvts, "treble",    trebleSlider);
        attMiddle    = std::make_unique<SliderAtt>(processor.apvts, "middle",    middleSlider);
        attBass      = std::make_unique<SliderAtt>(processor.apvts, "bass",      bassSlider);
        attReverb    = std::make_unique<SliderAtt>(processor.apvts, "reverb",    reverbSlider);
        attSpeed     = std::make_unique<SliderAtt>(processor.apvts, "speed",     speedSlider);
        attIntensity = std::make_unique<SliderAtt>(processor.apvts, "intensity", intensitySlider);
        attRoom      = std::make_unique<SliderAtt>(processor.apvts, "room",      roomSlider);
        attOutput    = std::make_unique<SliderAtt>(processor.apvts, "output",    outputSlider);

        attBright = std::make_unique<ButtonAtt>(processor.apvts, "bright", brightButton);
        attMod    = std::make_unique<ButtonAtt>(processor.apvts, "mod",    modButton);
        attCabSim = std::make_unique<ButtonAtt>(processor.apvts, "cabSim", cabSimButton);
        attPower  = std::make_unique<ButtonAtt>(processor.apvts, "power",  powerButton);

        startTimerHz(30);

        // MANDATORY: setSize() is always called LAST after all child components exist
        setSize(960, 310);
    }

    ~CrossfireAmpAudioProcessorEditor() override
    {
        stopTimer();
        setLookAndFeel(nullptr);
    }

    void paint(juce::Graphics& g) override
    {
        const auto full = getLocalBounds().toFloat();
        const auto topFace = full.withHeight(212.0f);
        const auto botStrip = full.withTop(212.0f);

        // 1. Brushed '78 Silverface Aluminum Upper Faceplate
        juce::ColourGradient aluGrad(juce::Colour(0xffe2e8f0), 0.0f, 0.0f,
                                     juce::Colour(0xffcbd5e1), 0.0f, 212.0f, false);
        aluGrad.addColour(0.30, juce::Colour(0xfff1f5f9));
        aluGrad.addColour(0.75, juce::Colour(0xffb8c4d0));
        g.setGradientFill(aluGrad);
        g.fillRect(topFace);

        // Subtle horizontal aluminum brush grain
        g.setColour(juce::Colours::white.withAlpha(0.14f));
        for (float y = 6.0f; y < 210.0f; y += 4.0f)
            g.drawHorizontalLine(static_cast<int>(y), 0.0f, full.getWidth());

        // Classic Silverface Blue Border & Divider Lines
        const juce::Colour sfBlue(0xff0369a1);
        g.setColour(sfBlue.withAlpha(0.85f));
        g.drawRect(topFace.reduced(10.0f), 1.6f);
        g.drawHorizontalLine(54, 18.0f, full.getWidth() - 18.0f);

        // Vertical section dividers (Preamp/EQ | Reverb | Vibrato)
        g.setColour(sfBlue.withAlpha(0.45f));
        g.drawVerticalLine(556, 62.0f, 194.0f);
        g.drawVerticalLine(676, 62.0f, 194.0f);

        // Faceplate Branding (Pure ASCII for MSVC safety)
        g.setColour(juce::Colour(0xff0c2340));
        g.setFont(Compat::makeFont(22.0f, true));
        g.drawText("CROSSFIRE", 24, 14, 180, 32, juce::Justification::centredLeft, false);

        g.setColour(sfBlue);
        g.setFont(Compat::makeFont(11.5f, true));
        g.drawText("70W UL SUPER  |  v9.4 RAW EDITION", 180, 21, 320, 22, juce::Justification::centredLeft, false);

        // Section Headers
        g.setColour(sfBlue);
        g.setFont(Compat::makeFont(9.5f, true));
        g.drawText("VIBRATO CHANNEL", 136, 58, 410, 14, juce::Justification::centred, false);
        g.drawText("SPRING TANK",     560, 58, 112, 14, juce::Justification::centred, false);
        g.drawText("OPTO TREMOLO",    682, 58, 250, 14, juce::Justification::centred, false);

        // Ruby Jewel Pilot Lamp (Top Right)
        const bool pwrOn = powerButton.getToggleState();
        const float jx = 918.0f, jy = 32.0f, jr = 11.0f;
        g.setColour(juce::Colour(0xff334155));
        g.fillEllipse(jx - jr - 2.5f, jy - jr - 2.5f, (jr + 2.5f) * 2.0f, (jr + 2.5f) * 2.0f);
        if (pwrOn)
        {
            g.setColour(juce::Colour(0xffef4444).withAlpha(0.45f));
            g.fillEllipse(jx - jr - 6.0f, jy - jr - 6.0f, (jr + 6.0f) * 2.0f, (jr + 6.0f) * 2.0f);
        }
        juce::ColourGradient jewelGrad(pwrOn ? juce::Colour(0xfffef08a) : juce::Colour(0xff450a0a),
                                       jx - 3.0f, jy - 3.0f,
                                       pwrOn ? juce::Colour(0xffdc2626) : juce::Colour(0xff1c0505),
                                       jx + jr, jy + jr, true);
        g.setGradientFill(jewelGrad);
        g.fillEllipse(jx - jr, jy - jr, jr * 2.0f, jr * 2.0f);

        // 2. Bottom Dark Anodized Studio Utility Strip
        juce::ColourGradient stripGrad(juce::Colour(0xff141820), 0.0f, 212.0f,
                                       juce::Colour(0xff0b0e13), 0.0f, 310.0f, false);
        g.setGradientFill(stripGrad);
        g.fillRect(botStrip);

        g.setColour(juce::Colour(0xff334155));
        g.drawHorizontalLine(212, 0.0f, full.getWidth());

        // Input Level 3-Color LED (Green: Clean | Yellow: Sweet Spot | Red: >-12 dBFS Hot Push)
        const float ledCx = 122.0f;
        const float ledCy = 252.0f;
        const float peakDb = (displayedPeak > 1.0e-5f) ? (20.0f * std::log10(displayedPeak)) : -100.0f;

        juce::Colour ledCol(0xff1e293b);
        bool lit = false;
        if (pwrOn && peakDb > -48.0f)
        {
            lit = true;
            if (peakDb >= -12.0f)      ledCol = juce::Colour(0xffef4444); // Red: Hot Push
            else if (peakDb >= -24.0f) ledCol = juce::Colour(0xfffacc15); // Yellow: Sweet Spot
            else                       ledCol = juce::Colour(0xff22c55e); // Green: Clean
        }

        g.setColour(juce::Colour(0xff090b0f));
        g.fillEllipse(ledCx - 8.0f, ledCy - 8.0f, 16.0f, 16.0f);
        if (lit)
        {
            g.setColour(ledCol.withAlpha(0.35f));
            g.fillEllipse(ledCx - 11.0f, ledCy - 11.0f, 22.0f, 22.0f);
        }
        g.setColour(ledCol);
        g.fillEllipse(ledCx - 5.5f, ledCy - 5.5f, 11.0f, 11.0f);

        g.setColour(juce::Colour(0xff94a3b8));
        g.setFont(Compat::makeFont(9.0f, true));
        g.drawText("IN LED", static_cast<int>(ledCx - 24), 270, 48, 14, juce::Justification::centred, false);

        // Status info text in bottom center
        const bool modOn = modButton.getToggleState();
        const bool cabOn = cabSimButton.getToggleState();
        juce::String modeStr = modOn ? "DIAZ MOD (100k / V1 PULLED / TIGHT B+)" : "STOCK '78 70W ULTRALINEAR";
        modeStr += cabOn ? "  |  4x10 CTS CAB ON" : "  |  PURE DI (EXTERNAL IR READY)";
        g.setColour(juce::Colour(0xff94a3b8));
        g.setFont(Compat::makeFont(10.5f, false));
        g.drawText(modeStr, 178, 250, 440, 20, juce::Justification::centred, false);
    }

    void resized() override
    {
        // Left switches on Silverface panel
        brightButton.setBounds(24, 92, 92, 30);
        modButton.setBounds(24, 134, 92, 30);

        // Main 7 Vintage Amp Knobs on Silverface panel
        auto placeMainKnob = [](juce::Slider& s, juce::Label& l, int cx)
        {
            s.setBounds(cx - 38, 84, 76, 76);
            l.setBounds(cx - 44, 164, 88, 18);
        };

        placeMainKnob(volumeSlider,    volumeLabel,    186);
        placeMainKnob(trebleSlider,    trebleLabel,    286);
        placeMainKnob(middleSlider,    middleLabel,    386);
        placeMainKnob(bassSlider,      bassLabel,      486);
        placeMainKnob(reverbSlider,    reverbLabel,    616);
        placeMainKnob(speedSlider,     speedLabel,     746);
        placeMainKnob(intensitySlider, intensityLabel, 856);

        // Bottom Studio Utility Strip
        auto placeMiniKnob = [](juce::Slider& s, juce::Label& l, int cx)
        {
            s.setBounds(cx - 25, 224, 50, 50);
            l.setBounds(cx - 36, 276, 72, 16);
        };

        placeMiniKnob(inTrimSlider, inTrimLabel, 56);
        cabSimButton.setBounds(642, 244, 88, 30);
        placeMiniKnob(roomSlider,   roomLabel,   778);
        placeMiniKnob(outputSlider, outputLabel, 846);
        powerButton.setBounds(884, 244, 62, 30);

        // Visually dim Room when Cab Sim is bypassed & Tremolo when Diaz Mod is ON
        const bool cabOn = cabSimButton.getToggleState();
        roomSlider.setAlpha(cabOn ? 1.0f : 0.35f);
        roomLabel.setAlpha(cabOn ? 1.0f : 0.35f);

        const bool modOn = modButton.getToggleState();
        speedSlider.setAlpha(modOn ? 0.40f : 1.0f);
        intensitySlider.setAlpha(modOn ? 0.40f : 1.0f);
    }

private:
    void timerCallback() override
    {
        const float nextPeak = processor.inputPeakAtomic.load(std::memory_order_relaxed);
        const bool cabOn = cabSimButton.getToggleState();
        const bool modOn = modButton.getToggleState();
        const bool pwrOn = powerButton.getToggleState();

        const bool stateChanged = (cabOn != lastCabUI || modOn != lastModUI || pwrOn != lastPwrUI);
        if (stateChanged)
        {
            lastCabUI = cabOn;
            lastModUI = modOn;
            lastPwrUI = pwrOn;
            roomSlider.setAlpha(cabOn ? 1.0f : 0.35f);
            roomLabel.setAlpha(cabOn ? 1.0f : 0.35f);
            speedSlider.setAlpha(modOn ? 0.40f : 1.0f);
            intensitySlider.setAlpha(modOn ? 0.40f : 1.0f);
            repaint();
        }
        else if (std::abs(nextPeak - displayedPeak) > 0.004f)
        {
            displayedPeak = nextPeak;
            repaint(96, 234, 52, 54);
        }
    }

    CrossfireAmpAudioProcessor& processor;
    CrossfireLookAndFeel lnf;

    juce::Slider inTrimSlider, volumeSlider, trebleSlider, middleSlider, bassSlider;
    juce::Slider reverbSlider, speedSlider, intensitySlider, roomSlider, outputSlider;
    juce::Label  inTrimLabel,  volumeLabel,  trebleLabel,  middleLabel,  bassLabel;
    juce::Label  reverbLabel,  speedLabel,   intensityLabel, roomLabel,  outputLabel;

    juce::ToggleButton brightButton, modButton, cabSimButton, powerButton;

    using SliderAtt = juce::AudioProcessorValueTreeState::SliderAttachment;
    using ButtonAtt = juce::AudioProcessorValueTreeState::ButtonAttachment;

    std::unique_ptr<SliderAtt> attInTrim, attVolume, attTreble, attMiddle, attBass;
    std::unique_ptr<SliderAtt> attReverb, attSpeed, attIntensity, attRoom, attOutput;
    std::unique_ptr<ButtonAtt> attBright, attMod, attCabSim, attPower;

    float displayedPeak = 0.0f;
    bool  lastCabUI     = true;
    bool  lastModUI     = false;
    bool  lastPwrUI     = true;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(CrossfireAmpAudioProcessorEditor)
};

juce::AudioProcessorEditor* CrossfireAmpAudioProcessor::createEditor()
{
    return new CrossfireAmpAudioProcessorEditor(*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new CrossfireAmpAudioProcessor();
}
