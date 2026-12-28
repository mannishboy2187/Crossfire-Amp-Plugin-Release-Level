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
// CROSSFIRE AMP PLUGIN - RAW / GRITTY ANALOG EDITION (v9.4 — CRISP 12AX7 BITE & TIGHT CLASS-AB1 6L6GC)
// Dedicated Flagship: '78 Silverface SupaDupa Reverb (70W Ultralinear, 4x10" CTS)
//                     + Authentic Cesar Diaz Mod + Phase-Safe True Stereo Studio Room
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

    constexpr double kHiZInputCalibrationGain = 2.8183829;

    inline double computeMasterGain(double masterDial) noexcept
    {
        return std::pow(std::clamp(masterDial, 0.0, 10.0) / 10.0, 1.35) * 1.36;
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

            if ((++renormCounter & 1023) == 0)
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

            const double kLowSplit = std::tan(std::min(kPi * 165.0 / fs, 1.45));
            lowSplitG       = kLowSplit / (1.0 + kLowSplit);
            ctsAttackAlpha  = timeConstantToAlpha(0.015, fs);
            ctsReleaseAlpha = timeConstantToAlpha(0.095, fs);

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
            nfbState      = 0.0;
            ulScreenFb    = 0.0;
            piHpState     = 0.0;
            otSubState    = 0.0;
            otCoreState   = 0.0;
            otHfState     = 0.0;
            outDcState    = 0.0;
            otPrevH       = 0.0;
            otMirr        = 0.0;
            coneEnv       = 0.0;
            lowSplitState = 0.0;
            ltpSatP.reset();
            ltpSatN.reset();
            tube6L6Pos.reset();
            tube6L6Neg.reset();
            otCoreSat.reset();
            coneSat.reset();
            for (int i = 0; i < 2; ++i)
                rlZ1[i] = rlZ2[i] = 0.0;
        }

        void sanitize() noexcept
        {
            nfbState      = flushDenormal(nfbState);
            ulScreenFb    = flushDenormal(ulScreenFb);
            piHpState     = flushDenormal(piHpState);
            otSubState    = flushDenormal(otSubState);
            otCoreState   = flushDenormal(otCoreState);
            otHfState     = flushDenormal(otHfState);
            outDcState    = flushDenormal(outDcState);
            otPrevH       = flushDenormal(otPrevH);
            otMirr        = flushDenormal(otMirr);
            coneEnv       = flushDenormal(coneEnv);
            lowSplitState = flushDenormal(lowSplitState);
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

            // 2. Closed-Loop Global Negative Feedback (v9.4)
            const double nfbBeta = currentMod ? 0.22 : 0.29;

            // 3. Differential 2-Branch 12AT7 Long-Tailed Pair PI (B+3 Coupled, ADAA-LUT)
            const double piDiff = piCoupled - nfbBeta * nfbState;
            const double ltpP = rc.ltpPHeadroom * ltpSatP.process(( piDiff + rc.ltpBiasP) * rc.invLtpP, lut);
            const double ltpN = rc.ltpNHeadroom * ltpSatN.process((-piDiff + rc.ltpBiasN) * rc.invLtpN, lut);
            const double piOut = 0.5 * (ltpP - ltpN);

            // 4. Tight Fixed-Bias Class-AB1 Dual 6L6GC Push-Pull w/ 40% UL Screen Tap (v9.4)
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

            // 6. Reactive 4x10" CTS Speaker Impedance Load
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
            const double out = (loadedOut - dcLp) * modLevelMatch;

            (void)cabSimOn;
            return out;
        }

    private:
        void updateReactiveLoad(bool crossfireMod) noexcept
        {
            const double resGainDb = crossfireMod ? 1.05 : 1.15;
            const double indGainDb = crossfireMod ? 0.85 : 0.75;

            modLevelMatch = crossfireMod ? 0.72 : 0.92;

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
        AdAaSymSat     coneSat;

        double rlB0[2] = { 1.0, 1.0 }, rlB1[2] = { 0.0, 0.0 }, rlB2[2] = { 0.0, 0.0 };
        double rlA1[2] = { 0.0, 0.0 }, rlA2[2] = { 0.0, 0.0 };
        double rlZ1[2] = { 0.0, 0.0 }, rlZ2[2] = { 0.0, 0.0 };

        double coneEnv = 0.0;
        double lowSplitG = 0.0027;
        double lowSplitState = 0.0;
        double ctsAttackAlpha = 0.00035, ctsReleaseAlpha = 0.000055;
    };
// ==================== 여기까지 교체 (바로 아래에 constexpr double kSupaCtsIrSampleRate 가 오면 끝!) ====================
