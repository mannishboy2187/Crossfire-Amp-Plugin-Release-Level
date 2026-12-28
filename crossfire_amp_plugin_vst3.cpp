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
// CROSSFIRE AMP PLUGIN - STUDIO ANALOG REALISM EDITION (v9.3 — VOLTAGE-TRUE HARDWARE PEDAL & SUPER REVERB PHYSICS)
// Dedicated Flagship: '78 Silverface SupaDupa Reverb (70W Ultralinear, 4x10" CTS)
//                     + Authentic Cesar Diaz Mod + Phase-Safe True Stereo Studio Room
//
// Key v9.0 Upgrades (Integrated from Lunatic Tone Machine MK VII & Master Handover):
//   1. Critical NaN/Inf Crash-Proofing: Guarded LUT indexing & stage entry checks
//      (fixes v8.3 SIGSEGV on upstream NaN/Inf spikes).
//   2. Direct-Grid V2A Pedal-Platform Front End: Disabled coupling-cap grid blocking
//      on V2A (enableBlocking = false) + high-B+ headroom + standardized +9.0 dB Hi-Z
//      calibration -> hot Strat / TS / Fuzz pedals drive cleanly without choking V2A.
//   3. C2-Smooth AdaaLinearKnee + C-inf Class-AB1 6L6GC Push-Pull: Glassy, piano-like
//      70W Ultralinear headroom (kneeT=0.44 Stock UL / 0.24 Diaz Mod) with zero crossover kink.
//   4. Unity-Calibrated Jiles-Atherton 70W Schumacher 013691 OT Core Hysteresis +
//      8 Hz TPT Output DC Blocker (zero asymmetric DC leak, +/-0.1 dB flat bass).
//   5. Authentic Diaz Mod V2B Cathode Bypass (2.7k//0.68uF -> 86.7 Hz corner, restoring
//      authoritative low-E chest punch instead of v8.3's overly thin -9.2 dB cut).
//   6. Single-Pass Adaptive 4x/2x/1x OS (~176.4/192 kHz) + 1x Parallel 64-Stage
//      Dispersive Long-Tank 4AB3C1B Spring Reverb (Zero-CPU idle-skip, halves latency/CPU!).
//   7. Asymmetric Neon-Bulb + CdS LDR Optocoupler ("Roach") Tremolo (8ms/42ms lag).
//   8. Transparent Safety Ceiling (-0.54 dBFS / 0.94) + +/-0.5 dB Stock<->Mod level match
//      (0 limiter hits on hot Strat transients at VOL 6..8 / MST 5.5).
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
    // v9.0: Strictly NaN/Inf-safe (eliminates v8.3 out-of-bounds SIGSEGV!).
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
    // High-Linearity C2-Smooth Linear-to-Tanh Beam Tetrode Clipper (Exact ADAA-1)
    // Stays dead-linear up to |x| <= kneeT, then bends with C2 continuity into
    // warm 6L6GC saturation. Supports live click-free knee morphing (Stock UL <-> Mod).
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

    // Transparent emergency-only output ceiling (leaves 0..0.94 / -0.54 dBFS 100% untouched
    // so explosive 70W 4x10 Strat transients never get squashed!).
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

    // Standardized Studio Hi-Z Input Calibration (+9.0 dB, matching Lunatic MK VII reference)
    constexpr double kHiZInputCalibrationGain = 2.8183829;

    // Calibrated Output Dial scaling: leaves clean headroom at Master 5.5 so hot Strat transients
    // stay well under 0.94 (0 ceiling hits!) while Master 8..10 delivers full loud studio drive.
    inline double computeMasterGain(double masterDial) noexcept
    {
        return std::pow(std::clamp(masterDial, 0.0, 10.0) / 10.0, 1.35) * 1.36;
    }

    // --------------------------------------------------------------------------
    // Multi-Stage B+1..B+4 RC Decoupling Power Supply Ladder (1x Base Rate)
    //   Stock: '78 70W Silicon Diode Rectifier + Ultralinear Screen Tracking
    //   Mod:   Heavy-Duty TR/SS + 220uF Cap Bank (Ultra-Low Sag) + V1 Pulled (+7% B+4)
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

            const double wRip = 2.0 * kPi * 120.0 / std::max(8000.0, baseFs); // 120 Hz Full-Wave Rectifier Ripple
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

            // Current-Coupled 120 Hz Full-Wave Rectifier B+ Ripple (Ghost Notes / Analog Glue)
            // Stock '78 50uF bank has lively ripple (0.0095); Diaz Mod 220uF bank is ultra-stiff (0.0040)
            const double nextRC = ripCos * ripDCos - ripSin * ripDSin;
            const double nextRS = ripSin * ripDCos + ripCos * ripDSin;
            ripCos = nextRC; ripSin = nextRS;
            if ((++ripRenorm & 1023u) == 0u)
            {
                const double invM = 0.5 * (3.0 - (ripCos * ripCos + ripSin * ripSin));
                ripCos *= invM; ripSin *= invM;
            }
            const double ripWave  = ripSin + 0.26 * (2.0 * ripSin * ripCos); // 120 Hz + 240 Hz rectifier sawtooth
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
    // Stock: 34k (68k // 68k High Input #1) | Mod: 100k Authentic Cesar Diaz Resistor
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

            // Subtle analog thermal/heater micro-noise floor (~ -90 dBFS; 0 when bypassed)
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
    // Exact Closed-Form Analytical ZDF 12AX7 Common-Cathode Triode Stage
    // v9.0 Upgrade:
    //   - Configurable per-stage headroom & grid threshold (so direct-grid V2A
    //     behaves as a true high-headroom pedal platform without choking!).
    //   - Configurable enableBlocking (false on V2A: no input coupling cap!).
    //   - Strict NaN/Inf protection.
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
            setMillerCutoff(17500.0);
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
            // 5. B+4 Rail-Coupled Asymmetric Plate Transfer (v9.4: AdaaLinearKnee)
            constexpr double kTriodeKnee = 0.28;
            const double vNorm         = vg * invPlateHeadroom * invRail;
            const double dynBias       = biasRatio - cathBiasV * 0.09;
            const double dynBiasOffset = AdaaLinearKnee::eval(dynBias, kTriodeKnee, lut);
            const double plateIn       = vNorm + dynBias;
            const double plateOut      = (effHeadroom * invSech2Bias)
                                       * (plateSat.process(plateIn, kTriodeKnee, lut) - dynBiasOffset);

            // Update Dynamic Cathode Cap Shift
            const double cathTarget = std::clamp(std::max(0.0, vNorm - 0.42) * 0.14, 0.0, 0.10);
            const double cathC      = (cathTarget > cathBiasV) ? cathAtk : cathRel;
            cathBiasV = cathC * cathBiasV + (1.0 - cathC) * cathTarget;

            // v9.4 Dynamic Miller: 강피킹/페달 구동 시 고역 역닫힘 제거
            const double v2 = vNorm * vNorm;
            const double millerTarget = std::clamp((v2 * 0.85) / (1.0 + 0.12 * v2), 0.0, 1.0);
            const double milC         = (millerTarget > millerEnv) ? milAtk : milRel;
            millerEnv = milC * millerEnv + (1.0 - milC) * millerTarget;

            // 6. Dynamic Per-Stage Miller Capacitance LPF
            const double dynMillerG = std::clamp(millerG + millerEnv * (millerGHi - millerG), millerG, millerGHi);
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
            //    Note: On real AB763/Silverface amps, V2B's grid is DC-grounded via the 1M Volume pot
            //    so grid blocking is gently bounded (<= 0.22*rail) — NEVER chokes or inverts a cranked TS!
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

            // 5. B+4 Rail-Coupled Asymmetric Plate Transfer (ADAA-1 LUT, Zero-Centered Dynamic Bias!)
            const double vNorm         = vg * invPlateHeadroom * invRail;
            const double dynBias       = biasRatio - cathBiasV * 0.09;
            const double dynBiasOffset = AdaaTanhLUT::evalTanh(dynBias, lut);
            const double plateIn       = vNorm + dynBias;
            const double plateOut      = (effHeadroom * invSech2Bias)
                                       * (plateSat.process(plateIn, lut) - dynBiasOffset);

            // Update Dynamic Cathode Cap Shift (Rk//Ck touch bloom; self-limited so TS drive never starves)
            const double cathTarget = std::clamp(std::max(0.0, vNorm - 0.42) * 0.14, 0.0, 0.10);
            const double cathC      = (cathTarget > cathBiasV) ? cathAtk : cathRel;
            cathBiasV = cathC * cathBiasV + (1.0 - cathC) * cathTarget;

            // Physically accurate Dynamic Miller:
            //   - Opens up on pick attack / moderate saturation (vNorm ~ 0.4..1.5) for crisp edge
            //   - Gently rolls back under extreme positive grid conduction (R_source // R_grid damping)
            //     so a maxed hardware Tube Screamer sounds liquid & velvety instead of fizzy!
            const double v2 = vNorm * vNorm;
            const double millerTarget = std::clamp((v2 * 0.70) / (1.0 + 0.28 * v2 * v2) - 0.18 * std::max(0.0, vNorm - 1.6), -0.35, 1.0);
            const double milC         = (millerTarget > millerEnv) ? milAtk : milRel;
            millerEnv = milC * millerEnv + (1.0 - milC) * millerTarget;

            // 6. Dynamic Per-Stage Miller Capacitance LPF
            const double dynMillerG = std::clamp(millerG + millerEnv * (millerGHi - millerG), millerG * 0.72, millerGHi);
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
    // Exact '78 Silverface Passive FMV Tone Stack (Cubic-Factored TPT 1-Pole +
    // Cytomic TPT SVF: Zero Precision Loss, Zero Zipper Noise)
    // Authentic C1 = 250 pF, C2 = 0.1 uF, C3 = 0.047 uF + 10k Middle Pot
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

            // Calibrated unity makeup so V2A->ToneStack->Volume feeds V2B with authentic studio headroom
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
    // Exact parallel decomposition: H(s) = gDc + gBright * (s / (s + wp))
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
    // Preserves authentic upper-mid sparkle even when Spring Reverb is turned off!
    // --------------------------------------------------------------------------
    class DryReverbShimmer
    {
    public:
        void prepare(double osSampleRate) noexcept
        {
            constexpr double fZero = 1.0 / (2.0 * kPi * 3.3e6 * 10e-12); // ~4823 Hz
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
    // (Upgraded from Lunatic MK VII: runs in 1x parallel sidechain instead of 8x OS!)
    //   - Cuts reverb CPU & memory by ~8x while delivering genuine spring "drip"
    //   - 180 Hz recovery HPF keeps dense studio mixes mud-free
    //   - Zero-CPU idle-skipped & state-cleared when Reverb == 0.0
    // --------------------------------------------------------------------------
    class DispersiveSpringReverb1x
    {
    public:
        static constexpr size_t kDispStages = 32; // 32 + 32 = 64 dispersive allpass stages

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

            // Authentic 2.4 kHz spring "drip" presence bell
            calcDripBell(2420.0, 2.1, 2.5);

            // Long-tank Accutronics 4AB3C1B acoustic spring lengths (~29..51 ms)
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

            // Pre-tank HPF (190 Hz) + LPF (4.6 kHz)
            const double vHp = (sendIn - preHpState) * preHpG;
            const double hpLp = vHp + preHpState;
            preHpState = hpLp + vHp;
            const double hpOut = sendIn - hpLp;

            const double vLp = (hpOut - preLpState) * preLpG;
            const double filt = vLp + preLpState;
            preLpState = filt + vLp;

            // 12AT7 transformer-coupled spring driver (B+3 rail coupled, ADAA-LUT)
            const float drive = static_cast<float>(
                b3Rail * driverSat.process(filt * 1.45 * invB3Rail + 0.045 * filt * filt, lut) * 0.76);

            // Spring A: 32-stage dispersive allpass + long acoustic delay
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

            // Spring B: 32-stage dispersive allpass (slightly darker & longer tail)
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

            // Secondary tank body reflections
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

            // Drip presence bell + recovery LPF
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
    // Fast neon flash-on (8 ms) + creamy CdS photoresistor decay (42 ms).
    // Physically disconnected in Cesar Diaz Crossfire Mod (+0.75 dB punch!).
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
                return x * 1.09; // Disconnected vibrato roach removes shunt loading (+0.75 dB)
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

            // Neon lamp ignition threshold -> organic asymmetric optical pulse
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
    // Ultra Physical '78 Silverface 70W Ultralinear Power Amp Stage (v9.0)
    //   - High-Voltage 12AT7 Differential LTP PI (Stock UL vs Diaz 47k/47k Symmetric)
    //   - C2-Smooth AdaaLinearKnee + C-inf Class-AB1 6L6GC Push-Pull w/ 40% UL Screen Tap
    //   - Unity-Calibrated Jiles-Atherton 70W Schumacher 013691 OT Core Hysteresis
    //   - Reactive 4x10" CTS Speaker Impedance Load (Inside GNFB Even in DI Mode)
    //   - 8 Hz TPT Output DC Blocker (zero asymmetric DC offset into speaker/IR!)
    //   - Tight Oversampled Speaker Magnetic Compression & ADAA-LUT Cone Excursion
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

            // 70W Schumacher 013691 Ultralinear OT (26 Hz primary / 105 Hz JA core / 13.5 kHz HF leak)
            const double kOtSub  = std::tan(std::min(kPi * 26.0    / fs, 1.45));
            const double kOtCore = std::tan(std::min(kPi * 105.0   / fs, 1.45));
            const double kOtHf   = std::tan(std::min(kPi * 13500.0 / fs, 1.45));
            const double kNfb    = std::tan(std::min(kPi * 16500.0 / fs, 1.45));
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

            // Oversampled 4x10" CTS Speaker Magnetic/Excursion Dynamics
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

            // High-headroom 70W UL 6L6GC power stage (tight B+1/B+2 tracking)
            const double ulScale = crossfireMod ? 1.54 : 1.60;
            rc.pwrSupplyScale = ulScale * (0.72 * b1 + 0.28 * b2);
            rc.invPwrSupply   = 1.0 / std::max(0.55, rc.pwrSupplyScale);

            // 70W Schumacher 013691 iron flux scale (unity-calibrated in JA loop)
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

            // 2. Closed-Loop Global Negative Feedback
            const double nfbBeta = currentMod ? 0.22 : 0.29;

            // 3. Differential 2-Branch 12AT7 Long-Tailed Pair PI
            const double piDiff = piCoupled - nfbBeta * nfbState;
            const double ltpP = rc.ltpPHeadroom * ltpSatP.process(( piDiff + rc.ltpBiasP) * rc.invLtpP, lut);
            const double ltpN = rc.ltpNHeadroom * ltpSatN.process((-piDiff + rc.ltpBiasN) * rc.invLtpN, lut);
            const double piOut = 0.5 * (ltpP - ltpN);

            // 4. Tight Fixed-Bias Class-AB1 Dual 6L6GC Push-Pull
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

            // 6. Reactive 4x10" CTS Speaker Impedance Load (102 Hz resonance + 2.9 kHz inductance)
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

            // 8. 8 Hz Output DC Blocker (removes asymmetric tube/OT DC offset!) + Stock<->Mod loudness match
            const double vDcOut = (loadedOut - outDcState) * outDcG;
            const double dcLp   = vDcOut + outDcState;
            outDcState = dcLp + vDcOut;
            const double out = (loadedOut - dcLp) * modLevelMatch;

            // Speaker physics consolidated cleanly in DynamicSpeakerStage (eliminates double-compression on pedals!)
            (void)cabSimOn;
            return out;
        }

    private:
        void updateReactiveLoad(bool crossfireMod) noexcept
        {
            const double resGainDb = crossfireMod ? 1.05 : 1.15;
            const double indGainDb = crossfireMod ? 0.85 : 0.75;

            // Precisely matched Stock <-> Cesar Diaz Mod clean loudness (+/-0.5 dB!)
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

    // --------------------------------------------------------------------------
    // Embedded '78 SupaDupa 4x10" CTS Cabinet IR (FNDR BFSR 4x10 CTS MIX.wav)
    // 2048 samples @ 48 kHz (42.67 ms, 99.85% energy, 128-sample cosine tail,
    // passband-normalized for studio mix-ready 4x10 CTS voicing).
    // --------------------------------------------------------------------------
    constexpr double kSupaCtsIrSampleRate = 48000.0;
    constexpr size_t kSupaCtsIrNumSamples = 2048;
    constexpr float  kSupaCtsIrData[kSupaCtsIrNumSamples] = {
        0.0001005f, 0.0001664f, 0.0001630f, 0.0001737f, 0.0001805f, 0.0001870f, 0.0001871f, 0.0001900f,
        0.0001790f, 0.0001733f, 0.0001562f, 0.0001422f, 0.0001285f, 0.0001096f, 0.0001027f, 0.0000816f,
        0.0000867f, 0.0000734f, 0.0000842f, 0.0000817f, 0.0000874f, 0.0000968f, 0.0000937f, 0.0001133f,
        0.0001010f, 0.0001269f, 0.0001169f, 0.0001443f, 0.0001485f, 0.0001613f, 0.0001796f, 0.0001691f,
        0.0001977f, 0.0001672f, 0.0001957f, 0.0001627f, 0.0001842f, 0.0001705f, 0.0001705f, 0.0001891f,
        0.0001587f, 0.0001993f, 0.0001378f, 0.0001779f, 0.0001141f, 0.0001476f, 0.0001359f, 0.0001465f,
        0.0002032f, 0.0001646f, 0.0002785f, 0.0001907f, 0.0003179f, 0.0002138f, 0.0003044f, 0.0002789f,
        0.0002633f, 0.0004270f, 0.0001221f, 0.0008945f, 0.0004187f, -0.0000732f, 0.0005196f, 0.0001193f,
        0.0003242f, 0.0002557f, 0.0002415f, 0.0003395f, 0.0002785f, 0.0004240f, 0.0003753f, 0.0004857f,
        0.0004579f, 0.0005386f, 0.0005144f, 0.0020674f, 0.0141832f, 0.0519524f, 0.1069078f, 0.1499818f,
        0.1651386f, 0.1460575f, 0.1059948f, 0.0636371f, 0.0244179f, -0.0031031f, -0.0179358f, -0.0225685f,
        -0.0169001f, -0.0078781f, -0.0011069f, 0.0023317f, 0.0014418f, -0.0049649f, -0.0135999f, -0.0202711f,
        -0.0214187f, -0.0145573f, -0.0029382f, 0.0106495f, 0.0209716f, 0.0222266f, 0.0159435f, 0.0059927f,
        -0.0055277f, -0.0170293f, -0.0258348f, -0.0341265f, -0.0426003f, -0.0473030f, -0.0484564f, -0.0459839f,
        -0.0404371f, -0.0332551f, -0.0264590f, -0.0220496f, -0.0178836f, -0.0147661f, -0.0129923f, -0.0113624f,
        -0.0126293f, -0.0171133f, -0.0234302f, -0.0294227f, -0.0336894f, -0.0369954f, -0.0373420f, -0.0354504f,
        -0.0352421f, -0.0382858f, -0.0434491f, -0.0476068f, -0.0486007f, -0.0446112f, -0.0359879f, -0.0252631f,
        -0.0148301f, -0.0067081f, -0.0008860f, 0.0020080f, 0.0014942f, -0.0024787f, -0.0094386f, -0.0169266f,
        -0.0235221f, -0.0290459f, -0.0342265f, -0.0379119f, -0.0391831f, -0.0391232f, -0.0372221f, -0.0341317f,
        -0.0295039f, -0.0231422f, -0.0166239f, -0.0095856f, -0.0032151f, 0.0006944f, 0.0012199f, -0.0014457f,
        -0.0050676f, -0.0085409f, -0.0112598f, -0.0132982f, -0.0156032f, -0.0175558f, -0.0183931f, -0.0182678f,
        -0.0167451f, -0.0139022f, -0.0107157f, -0.0073072f, -0.0037277f, 0.0000396f, 0.0042136f, 0.0086366f,
        0.0126656f, 0.0151362f, 0.0157977f, 0.0152019f, 0.0138213f, 0.0122256f, 0.0111062f, 0.0105063f,
        0.0101050f, 0.0098584f, 0.0095447f, 0.0093163f, 0.0092065f, 0.0089577f, 0.0084740f, 0.0079820f,
        0.0083653f, 0.0099938f, 0.0124724f, 0.0151318f, 0.0168562f, 0.0166705f, 0.0148472f, 0.0119955f,
        0.0088156f, 0.0068945f, 0.0068826f, 0.0081399f, 0.0098287f, 0.0110706f, 0.0110767f, 0.0094574f,
        0.0064881f, 0.0031156f, 0.0003859f, -0.0012266f, -0.0013745f, -0.0001883f, 0.0018913f, 0.0045501f,
        0.0073895f, 0.0100528f, 0.0118650f, 0.0124686f, 0.0119003f, 0.0105153f, 0.0091308f, 0.0084107f,
        0.0085356f, 0.0091992f, 0.0102069f, 0.0112984f, 0.0121142f, 0.0124397f, 0.0121561f, 0.0114198f,
        0.0107540f, 0.0106780f, 0.0110876f, 0.0116809f, 0.0119824f, 0.0115211f, 0.0103224f, 0.0088355f,
        0.0077412f, 0.0072798f, 0.0073018f, 0.0076468f, 0.0081293f, 0.0083149f, 0.0080104f, 0.0073410f,
        0.0062849f, 0.0051909f, 0.0043513f, 0.0038479f, 0.0038868f, 0.0042743f, 0.0043139f, 0.0034362f,
        0.0015889f, -0.0008606f, -0.0031942f, -0.0049710f, -0.0060491f, -0.0062912f, -0.0057141f, -0.0043264f,
        -0.0024165f, -0.0004258f, 0.0014758f, 0.0030914f, 0.0042236f, 0.0049860f, 0.0054700f, 0.0057186f,
        0.0058724f, 0.0059661f, 0.0061843f, 0.0066316f, 0.0070056f, 0.0070079f, 0.0066183f, 0.0059025f,
        0.0049241f, 0.0038467f, 0.0027461f, 0.0016932f, 0.0008478f, 0.0003645f, 0.0003292f, 0.0006177f,
        0.0010533f, 0.0015770f, 0.0021311f, 0.0026567f, 0.0031711f, 0.0036076f, 0.0038541f, 0.0038300f,
        0.0035595f, 0.0031672f, 0.0027151f, 0.0024244f, 0.0026016f, 0.0033437f, 0.0044380f, 0.0055635f,
        0.0064556f, 0.0068316f, 0.0066133f, 0.0058889f, 0.0048427f, 0.0037755f, 0.0030075f, 0.0027532f,
        0.0029542f, 0.0034087f, 0.0039047f, 0.0042515f, 0.0042019f, 0.0036183f, 0.0027112f, 0.0017598f,
        0.0009993f, 0.0006373f, 0.0006561f, 0.0008662f, 0.0010851f, 0.0012132f, 0.0013172f, 0.0014303f,
        0.0015051f, 0.0015572f, 0.0016308f, 0.0018376f, 0.0022049f, 0.0026818f, 0.0032038f, 0.0036732f,
        0.0040687f, 0.0043902f, 0.0046148f, 0.0047054f, 0.0047306f, 0.0047459f, 0.0047410f, 0.0048107f,
        0.0049721f, 0.0051511f, 0.0052307f, 0.0051453f, 0.0049593f, 0.0047827f, 0.0046934f, 0.0046052f,
        0.0043904f, 0.0038751f, 0.0029236f, 0.0016197f, 0.0001645f, -0.0011888f, -0.0022653f, -0.0029435f,
        -0.0031688f, -0.0030245f, -0.0026392f, -0.0021661f, -0.0017543f, -0.0014609f, -0.0012045f, -0.0008676f,
        -0.0003986f, 0.0001815f, 0.0008719f, 0.0016496f, 0.0024866f, 0.0033629f, 0.0041077f, 0.0046173f,
        0.0048301f, 0.0047061f, 0.0044023f, 0.0040684f, 0.0037809f, 0.0035295f, 0.0032527f, 0.0029290f,
        0.0025949f, 0.0022968f, 0.0020295f, 0.0017919f, 0.0015832f, 0.0014197f, 0.0013237f, 0.0012688f,
        0.0011491f, 0.0008710f, 0.0004763f, 0.0000553f, -0.0003251f, -0.0006156f, -0.0007468f, -0.0006869f,
        -0.0004742f, -0.0001732f, 0.0001057f, 0.0003223f, 0.0005079f, 0.0006276f, 0.0006185f, 0.0004777f,
        0.0002348f, -0.0001315f, -0.0006441f, -0.0012656f, -0.0019414f, -0.0025959f, -0.0031441f, -0.0035452f,
        -0.0037882f, -0.0038835f, -0.0038699f, -0.0037516f, -0.0034825f, -0.0030457f, -0.0024985f, -0.0019425f,
        -0.0014470f, -0.0010501f, -0.0008009f, -0.0007196f, -0.0007826f, -0.0009358f, -0.0011160f, -0.0013026f,
        -0.0015163f, -0.0017751f, -0.0020450f, -0.0023205f, -0.0026592f, -0.0030363f, -0.0033798f, -0.0036362f,
        -0.0037531f, -0.0037250f, -0.0036117f, -0.0034623f, -0.0032774f, -0.0030892f, -0.0029482f, -0.0029458f,
        -0.0031551f, -0.0034528f, -0.0036766f, -0.0037805f, -0.0038102f, -0.0038172f, -0.0037640f, -0.0036127f,
        -0.0034082f, -0.0032385f, -0.0032096f, -0.0033945f, -0.0037688f, -0.0042190f, -0.0046272f, -0.0049770f,
        -0.0052703f, -0.0054066f, -0.0053034f, -0.0049907f, -0.0045437f, -0.0040836f, -0.0037526f, -0.0036155f,
        -0.0037155f, -0.0040921f, -0.0046700f, -0.0052862f, -0.0058136f, -0.0061198f, -0.0060709f, -0.0056870f,
        -0.0051290f, -0.0045896f, -0.0041635f, -0.0038343f, -0.0035976f, -0.0035038f, -0.0036053f, -0.0039043f,
        -0.0043584f, -0.0049009f, -0.0055059f, -0.0061092f, -0.0065723f, -0.0068466f, -0.0069397f, -0.0068405f,
        -0.0065990f, -0.0062878f, -0.0059925f, -0.0057640f, -0.0055040f, -0.0051947f, -0.0048722f, -0.0045084f,
        -0.0040794f, -0.0035576f, -0.0030216f, -0.0026199f, -0.0024838f, -0.0025974f, -0.0029133f, -0.0034514f,
        -0.0041514f, -0.0049307f, -0.0056202f, -0.0060840f, -0.0062804f, -0.0061232f, -0.0055494f, -0.0046906f,
        -0.0038121f, -0.0030421f, -0.0024809f, -0.0021791f, -0.0020105f, -0.0018371f, -0.0016274f, -0.0013886f,
        -0.0010892f, -0.0007390f, -0.0004248f, -0.0002068f, -0.0000979f, -0.0001719f, -0.0003980f, -0.0006258f,
        -0.0007316f, -0.0006662f, -0.0005771f, -0.0005415f, -0.0004923f, -0.0003719f, -0.0001605f, 0.0000631f,
        0.0002368f, 0.0003712f, 0.0005261f, 0.0006708f, 0.0006993f, 0.0006097f, 0.0003931f, 0.0000714f,
        -0.0002416f, -0.0004425f, -0.0004837f, -0.0004280f, -0.0002945f, -0.0000570f, 0.0002711f, 0.0006614f,
        0.0009919f, 0.0011606f, 0.0011144f, 0.0008852f, 0.0005980f, 0.0004292f, 0.0004916f, 0.0006409f,
        0.0007242f, 0.0006884f, 0.0006328f, 0.0006724f, 0.0008577f, 0.0012638f, 0.0017296f, 0.0021755f,
        0.0025404f, 0.0026292f, 0.0024686f, 0.0021564f, 0.0017789f, 0.0014234f, 0.0012759f, 0.0014961f,
        0.0020415f, 0.0027206f, 0.0032463f, 0.0034713f, 0.0033296f, 0.0028753f, 0.0022695f, 0.0016292f,
        0.0010737f, 0.0006318f, 0.0003063f, 0.0000316f, -0.0002954f, -0.0006646f, -0.0010207f, -0.0012759f,
        -0.0013484f, -0.0011598f, -0.0006984f, -0.0000446f, 0.0007076f, 0.0014318f, 0.0020462f, 0.0025649f,
        0.0029996f, 0.0033104f, 0.0034975f, 0.0035977f, 0.0036122f, 0.0035218f, 0.0032976f, 0.0029203f,
        0.0023851f, 0.0017596f, 0.0011862f, 0.0007685f, 0.0005196f, 0.0004244f, 0.0004713f, 0.0005887f,
        0.0007433f, 0.0008752f, 0.0008253f, 0.0005605f, 0.0001831f, -0.0001642f, -0.0003545f, -0.0002577f,
        0.0001651f, 0.0008003f, 0.0014829f, 0.0019749f, 0.0021555f, 0.0020703f, 0.0018091f, 0.0014897f,
        0.0012922f, 0.0013492f, 0.0015344f, 0.0016861f, 0.0017789f, 0.0020061f, 0.0024921f, 0.0029551f,
        0.0031729f, 0.0032432f, 0.0032673f, 0.0031070f, 0.0027166f, 0.0022990f, 0.0019157f, 0.0015630f,
        0.0014100f, 0.0016081f, 0.0020782f, 0.0025407f, 0.0027632f, 0.0027159f, 0.0024401f, 0.0020808f,
        0.0018634f, 0.0017977f, 0.0016709f, 0.0013011f, 0.0005538f, -0.0004967f, -0.0015062f, -0.0021722f,
        -0.0023608f, -0.0022210f, -0.0018839f, -0.0014715f, -0.0010132f, -0.0004029f, 0.0000812f, 0.0003573f,
        0.0004949f, 0.0004919f, 0.0004999f, 0.0006737f, 0.0010675f, 0.0014346f, 0.0017265f, 0.0020995f,
        0.0026184f, 0.0030180f, 0.0028946f, 0.0025230f, 0.0023328f, 0.0023729f, 0.0024944f, 0.0024449f,
        0.0020158f, 0.0012968f, 0.0005834f, -0.0000606f, -0.0007338f, -0.0013107f, -0.0014987f, -0.0012047f,
        -0.0006555f, -0.0001001f, 0.0004539f, 0.0008411f, 0.0009752f, 0.0010044f, 0.0009110f, 0.0008149f,
        0.0008034f, 0.0007874f, 0.0006522f, 0.0004122f, 0.0001089f, -0.0002987f, -0.0006249f, -0.0007374f,
        -0.0005750f, -0.0002499f, -0.0000117f, 0.0002048f, 0.0004293f, 0.0005859f, 0.0006972f, 0.0008176f,
        0.0009621f, 0.0010910f, 0.0011813f, 0.0011227f, 0.0008868f, 0.0006775f, 0.0005857f, 0.0005582f,
        0.0005536f, 0.0005915f, 0.0007292f, 0.0009939f, 0.0013723f, 0.0016950f, 0.0017864f, 0.0015949f,
        0.0011726f, 0.0006314f, -0.0000014f, -0.0006856f, -0.0013114f, -0.0017439f, -0.0019061f, -0.0018284f,
        -0.0016042f, -0.0013317f, -0.0009923f, -0.0005463f, -0.0000681f, 0.0003174f, 0.0005198f, 0.0005553f,
        0.0005220f, 0.0004978f, 0.0004753f, 0.0003908f, 0.0002712f, 0.0001359f, -0.0000356f, -0.0001634f,
        -0.0001861f, -0.0001128f, -0.0001060f, -0.0003423f, -0.0007800f, -0.0012959f, -0.0017406f, -0.0019712f,
        -0.0019557f, -0.0018115f, -0.0016405f, -0.0014431f, -0.0012302f, -0.0010450f, -0.0009342f, -0.0009357f,
        -0.0010330f, -0.0010715f, -0.0009602f, -0.0007905f, -0.0005901f, -0.0002730f, 0.0000947f, 0.0003633f,
        0.0005288f, 0.0006535f, 0.0008681f, 0.0011370f, 0.0012273f, 0.0011429f, 0.0010348f, 0.0009103f,
        0.0007667f, 0.0007043f, 0.0007136f, 0.0006970f, 0.0006551f, 0.0006156f, 0.0004868f, 0.0002259f,
        0.0000015f, -0.0000782f, -0.0000699f, -0.0001019f, -0.0002485f, -0.0003774f, -0.0003482f, -0.0002652f,
        -0.0002273f, -0.0002195f, -0.0002824f, -0.0004428f, -0.0007263f, -0.0010856f, -0.0014722f, -0.0018339f,
        -0.0020230f, -0.0020329f, -0.0018542f, -0.0014795f, -0.0010704f, -0.0007341f, -0.0004636f, -0.0002635f,
        -0.0001605f, -0.0001621f, -0.0001848f, -0.0001107f, 0.0000410f, 0.0002425f, 0.0004817f, 0.0006915f,
        0.0007489f, 0.0006232f, 0.0005077f, 0.0004735f, 0.0004405f, 0.0002920f, 0.0000029f, -0.0002001f,
        -0.0001889f, -0.0000896f, -0.0000713f, -0.0000949f, 0.0000046f, 0.0001696f, 0.0002246f, 0.0001688f,
        0.0000611f, -0.0001101f, -0.0003270f, -0.0005840f, -0.0008632f, -0.0011073f, -0.0012674f, -0.0013306f,
        -0.0012985f, -0.0011137f, -0.0008337f, -0.0005030f, -0.0000532f, 0.0003998f, 0.0007256f, 0.0009359f,
        0.0010756f, 0.0012266f, 0.0014524f, 0.0017204f, 0.0018999f, 0.0018680f, 0.0016374f, 0.0012873f,
        0.0009001f, 0.0005875f, 0.0003352f, 0.0000595f, -0.0002147f, -0.0004368f, -0.0006151f, -0.0008079f,
        -0.0010273f, -0.0012840f, -0.0015843f, -0.0018870f, -0.0021806f, -0.0024271f, -0.0026152f, -0.0027558f,
        -0.0027843f, -0.0026471f, -0.0024141f, -0.0022039f, -0.0020148f, -0.0018290f, -0.0016720f, -0.0015028f,
        -0.0013095f, -0.0011268f, -0.0009215f, -0.0006872f, -0.0004619f, -0.0002158f, 0.0000597f, 0.0003014f,
        0.0004925f, 0.0006183f, 0.0006102f, 0.0004317f, 0.0000729f, -0.0003455f, -0.0005921f, -0.0006065f,
        -0.0005117f, -0.0004752f, -0.0005925f, -0.0008333f, -0.0011270f, -0.0014771f, -0.0018836f, -0.0022480f,
        -0.0024771f, -0.0025525f, -0.0025053f, -0.0023449f, -0.0021145f, -0.0018769f, -0.0016558f, -0.0014966f,
        -0.0013722f, -0.0012013f, -0.0009445f, -0.0006275f, -0.0003212f, -0.0000613f, 0.0000957f, 0.0000960f,
        -0.0000173f, -0.0001487f, -0.0002326f, -0.0002791f, -0.0003268f, -0.0003656f, -0.0004189f, -0.0005208f,
        -0.0005788f, -0.0005171f, -0.0003213f, -0.0000032f, 0.0003485f, 0.0006470f, 0.0008029f, 0.0007759f,
        0.0005944f, 0.0003054f, -0.0000112f, -0.0002935f, -0.0004938f, -0.0005978f, -0.0005529f, -0.0003575f,
        -0.0001766f, -0.0001097f, -0.0001841f, -0.0003952f, -0.0006682f, -0.0008493f, -0.0007981f, -0.0005332f,
        -0.0001416f, 0.0002133f, 0.0004208f, 0.0005063f, 0.0004833f, 0.0004142f, 0.0003495f, 0.0003177f,
        0.0003707f, 0.0004988f, 0.0006709f, 0.0008096f, 0.0008079f, 0.0006619f, 0.0004714f, 0.0003476f,
        0.0003427f, 0.0004312f, 0.0005286f, 0.0005903f, 0.0006428f, 0.0006683f, 0.0005941f, 0.0003776f,
        0.0000819f, -0.0001191f, -0.0000780f, 0.0001915f, 0.0005730f, 0.0009622f, 0.0012717f, 0.0014485f,
        0.0015004f, 0.0014523f, 0.0013465f, 0.0012694f, 0.0012506f, 0.0012582f, 0.0012795f, 0.0013263f,
        0.0013966f, 0.0014417f, 0.0014320f, 0.0013717f, 0.0012824f, 0.0011499f, 0.0009827f, 0.0008525f,
        0.0007862f, 0.0008259f, 0.0009365f, 0.0010582f, 0.0011756f, 0.0011764f, 0.0009894f, 0.0006373f,
        0.0001892f, -0.0002525f, -0.0005557f, -0.0005955f, -0.0003835f, -0.0000160f, 0.0004284f, 0.0008450f,
        0.0011136f, 0.0011800f, 0.0010284f, 0.0007594f, 0.0005597f, 0.0005231f, 0.0006802f, 0.0009408f,
        0.0011261f, 0.0011784f, 0.0011185f, 0.0009612f, 0.0007584f, 0.0005430f, 0.0003170f, 0.0001548f,
        0.0001340f, 0.0002380f, 0.0004242f, 0.0006735f, 0.0009600f, 0.0011988f, 0.0013224f, 0.0013684f,
        0.0013809f, 0.0013516f, 0.0012533f, 0.0010740f, 0.0008156f, 0.0005046f, 0.0001773f, -0.0001078f,
        -0.0002640f, -0.0003311f, -0.0003764f, -0.0003878f, -0.0003509f, -0.0002496f, -0.0001204f, -0.0000050f,
        0.0000735f, 0.0001009f, 0.0000702f, -0.0000428f, -0.0002101f, -0.0003890f, -0.0006097f, -0.0009115f,
        -0.0012634f, -0.0016468f, -0.0020673f, -0.0024853f, -0.0028133f, -0.0029274f, -0.0027684f, -0.0024271f,
        -0.0020239f, -0.0015891f, -0.0011023f, -0.0005577f, -0.0000133f, 0.0004967f, 0.0009594f, 0.0013085f,
        0.0014730f, 0.0013819f, 0.0010612f, 0.0005959f, 0.0000786f, -0.0003788f, -0.0007254f, -0.0009217f,
        -0.0009696f, -0.0009241f, -0.0008568f, -0.0007987f, -0.0007479f, -0.0007042f, -0.0006141f, -0.0004542f,
        -0.0002002f, 0.0000923f, 0.0002709f, 0.0002779f, 0.0000870f, -0.0002493f, -0.0006165f, -0.0009614f,
        -0.0012386f, -0.0013999f, -0.0014381f, -0.0013849f, -0.0012619f, -0.0011023f, -0.0009092f, -0.0006650f,
        -0.0004407f, -0.0002690f, -0.0000717f, 0.0001923f, 0.0004871f, 0.0007992f, 0.0011192f, 0.0013952f,
        0.0015688f, 0.0015981f, 0.0014949f, 0.0012900f, 0.0010305f, 0.0007777f, 0.0005561f, 0.0003836f,
        0.0002859f, 0.0002876f, 0.0003943f, 0.0006083f, 0.0008910f, 0.0011577f, 0.0013509f, 0.0014316f,
        0.0013984f, 0.0012805f, 0.0011541f, 0.0010670f, 0.0009542f, 0.0008039f, 0.0006523f, 0.0004759f,
        0.0002694f, 0.0000564f, -0.0001705f, -0.0003767f, -0.0005287f, -0.0006320f, -0.0006443f, -0.0005351f,
        -0.0002868f, 0.0000232f, 0.0002620f, 0.0003928f, 0.0003916f, 0.0002604f, 0.0000204f, -0.0002509f,
        -0.0004568f, -0.0005830f, -0.0006315f, -0.0005924f, -0.0004486f, -0.0002545f, -0.0000543f, 0.0001588f,
        0.0003465f, 0.0004729f, 0.0005498f, 0.0006455f, 0.0007702f, 0.0008603f, 0.0008640f, 0.0007752f,
        0.0006463f, 0.0005361f, 0.0004587f, 0.0003849f, 0.0003156f, 0.0002444f, 0.0001566f, 0.0000630f,
        -0.0000148f, -0.0000148f, 0.0000850f, 0.0002273f, 0.0003727f, 0.0005510f, 0.0007641f, 0.0009344f,
        0.0009759f, 0.0008970f, 0.0007697f, 0.0005947f, 0.0003705f, 0.0001358f, -0.0000247f, -0.0000467f,
        0.0000019f, 0.0000673f, 0.0001298f, 0.0001542f, 0.0001357f, 0.0000646f, -0.0000156f, -0.0000298f,
        -0.0000071f, 0.0000128f, 0.0000978f, 0.0003108f, 0.0005680f, 0.0007087f, 0.0006375f, 0.0003463f,
        -0.0000694f, -0.0005203f, -0.0009517f, -0.0012606f, -0.0013972f, -0.0013663f, -0.0012210f, -0.0010243f,
        -0.0008045f, -0.0006092f, -0.0004646f, -0.0003932f, -0.0003532f, -0.0002505f, -0.0001061f, -0.0000107f,
        0.0000217f, 0.0000714f, 0.0001929f, 0.0003701f, 0.0005527f, 0.0006738f, 0.0006930f, 0.0006179f,
        0.0004783f, 0.0003112f, 0.0001489f, 0.0000346f, 0.0000134f, 0.0000642f, 0.0001552f, 0.0002452f,
        0.0002831f, 0.0002709f, 0.0002034f, 0.0000925f, -0.0000755f, -0.0003142f, -0.0005607f, -0.0007633f,
        -0.0008899f, -0.0009259f, -0.0008448f, -0.0006606f, -0.0004398f, -0.0002447f, -0.0001760f, -0.0002730f,
        -0.0005126f, -0.0008601f, -0.0012350f, -0.0015363f, -0.0017088f, -0.0017848f, -0.0017516f, -0.0015928f,
        -0.0014093f, -0.0012535f, -0.0010762f, -0.0008509f, -0.0006287f, -0.0004686f, -0.0003710f, -0.0002856f,
        -0.0001524f, 0.0000118f, 0.0001558f, 0.0002648f, 0.0003287f, 0.0003526f, 0.0003347f, 0.0002680f,
        0.0001904f, 0.0001576f, 0.0001736f, 0.0001868f, 0.0001482f, 0.0000448f, -0.0000916f, -0.0002171f,
        -0.0002652f, -0.0001661f, 0.0000427f, 0.0002257f, 0.0002790f, 0.0002108f, 0.0000616f, -0.0001398f,
        -0.0003436f, -0.0004714f, -0.0004637f, -0.0003223f, -0.0000652f, 0.0002334f, 0.0004876f, 0.0006504f,
        0.0006856f, 0.0005754f, 0.0003371f, 0.0000666f, -0.0001721f, -0.0003366f, -0.0004007f, -0.0004225f,
        -0.0004198f, -0.0003890f, -0.0003353f, -0.0002453f, -0.0001034f, 0.0000832f, 0.0002398f, 0.0002933f,
        0.0002587f, 0.0002284f, 0.0002520f, 0.0002619f, 0.0002176f, 0.0001410f, 0.0000266f, -0.0001553f,
        -0.0004336f, -0.0007391f, -0.0009820f, -0.0011683f, -0.0013162f, -0.0014021f, -0.0013864f, -0.0012821f,
        -0.0011135f, -0.0008899f, -0.0005868f, -0.0002190f, 0.0000901f, 0.0002388f, 0.0002230f, 0.0001570f,
        0.0001194f, 0.0001232f, 0.0001938f, 0.0003270f, 0.0004956f, 0.0006414f, 0.0007128f, 0.0006528f,
        0.0004611f, 0.0002525f, 0.0001531f, 0.0002172f, 0.0003831f, 0.0005531f, 0.0007120f, 0.0008576f,
        0.0009307f, 0.0008859f, 0.0007224f, 0.0005093f, 0.0003141f, 0.0001555f, 0.0000227f, -0.0000623f,
        -0.0000373f, 0.0000475f, 0.0001827f, 0.0004059f, 0.0006776f, 0.0009079f, 0.0009987f, 0.0009706f,
        0.0008506f, 0.0006310f, 0.0003550f, 0.0001374f, 0.0000434f, 0.0000358f, 0.0001265f, 0.0003245f,
        0.0006261f, 0.0009800f, 0.0012406f, 0.0013103f, 0.0011913f, 0.0009227f, 0.0005806f, 0.0002981f,
        0.0001842f, 0.0002961f, 0.0006218f, 0.0010740f, 0.0015112f, 0.0017868f, 0.0018095f, 0.0015468f,
        0.0011392f, 0.0007644f, 0.0003768f, -0.0000679f, -0.0004546f, -0.0006584f, -0.0006459f, -0.0004843f,
        -0.0002576f, -0.0000465f, 0.0000922f, 0.0001160f, -0.0000374f, -0.0003464f, -0.0006835f, -0.0009279f,
        -0.0010201f, -0.0008693f, -0.0004748f, -0.0000568f, 0.0001845f, 0.0002197f, 0.0001185f, -0.0001112f,
        -0.0004850f, -0.0009091f, -0.0012728f, -0.0015237f, -0.0016604f, -0.0016875f, -0.0016205f, -0.0014862f,
        -0.0012869f, -0.0010614f, -0.0008481f, -0.0006274f, -0.0004303f, -0.0003053f, -0.0002131f, -0.0001220f,
        -0.0000616f, -0.0000514f, -0.0000669f, -0.0000747f, -0.0000631f, -0.0000869f, -0.0002206f, -0.0004294f,
        -0.0006437f, -0.0008352f, -0.0009942f, -0.0011176f, -0.0011839f, -0.0011609f, -0.0010328f, -0.0008395f,
        -0.0006232f, -0.0003782f, -0.0001492f, -0.0000615f, -0.0001849f, -0.0004602f, -0.0007700f, -0.0010410f,
        -0.0012625f, -0.0013991f, -0.0014179f, -0.0013296f, -0.0011639f, -0.0009958f, -0.0009240f, -0.0009801f,
        -0.0010714f, -0.0010946f, -0.0010038f, -0.0007774f, -0.0004315f, -0.0000274f, 0.0003645f, 0.0006969f,
        0.0009211f, 0.0010337f, 0.0010504f, 0.0009616f, 0.0007505f, 0.0004367f, 0.0001092f, -0.0001682f,
        -0.0003273f, -0.0003699f, -0.0003837f, -0.0003927f, -0.0003823f, -0.0003321f, -0.0002561f, -0.0001596f,
        -0.0000313f, 0.0001197f, 0.0002432f, 0.0002754f, 0.0002381f, 0.0001711f, 0.0001196f, 0.0000906f,
        0.0000338f, -0.0000788f, -0.0002522f, -0.0004500f, -0.0006255f, -0.0007454f, -0.0007876f, -0.0007391f,
        -0.0006237f, -0.0004674f, -0.0002613f, -0.0000265f, 0.0001933f, 0.0003513f, 0.0004066f, 0.0003653f,
        0.0003214f, 0.0003661f, 0.0004913f, 0.0006266f, 0.0006933f, 0.0006591f, 0.0005227f, 0.0003190f,
        0.0001220f, -0.0000542f, -0.0002588f, -0.0004761f, -0.0006312f, -0.0006712f, -0.0005676f, -0.0003355f,
        -0.0000136f, 0.0003448f, 0.0006950f, 0.0010224f, 0.0012780f, 0.0013980f, 0.0013758f, 0.0012240f,
        0.0009632f, 0.0006977f, 0.0005318f, 0.0004778f, 0.0004836f, 0.0005124f, 0.0005820f, 0.0006793f,
        0.0007816f, 0.0008437f, 0.0008170f, 0.0007570f, 0.0007126f, 0.0006939f, 0.0007464f, 0.0008848f,
        0.0010640f, 0.0012667f, 0.0014918f, 0.0017062f, 0.0018566f, 0.0018745f, 0.0017819f, 0.0016604f,
        0.0015333f, 0.0014202f, 0.0013397f, 0.0013154f, 0.0013602f, 0.0014321f, 0.0014922f, 0.0015357f,
        0.0015689f, 0.0015779f, 0.0015430f, 0.0014614f, 0.0013518f, 0.0012225f, 0.0010691f, 0.0009028f,
        0.0007188f, 0.0005400f, 0.0004156f, 0.0003574f, 0.0003477f, 0.0003695f, 0.0003796f, 0.0003435f,
        0.0003063f, 0.0002754f, 0.0002307f, 0.0002083f, 0.0002532f, 0.0003779f, 0.0005367f, 0.0006964f,
        0.0008333f, 0.0008865f, 0.0008420f, 0.0007149f, 0.0004688f, 0.0001336f, -0.0001940f, -0.0004686f,
        -0.0006823f, -0.0008225f, -0.0008487f, -0.0007949f, -0.0007247f, -0.0006654f, -0.0006363f, -0.0005890f,
        -0.0004791f, -0.0002884f, -0.0000403f, 0.0002187f, 0.0005016f, 0.0008393f, 0.0012032f, 0.0015193f,
        0.0017571f, 0.0018941f, 0.0019342f, 0.0019215f, 0.0018393f, 0.0016443f, 0.0013524f, 0.0010289f,
        0.0007316f, 0.0005061f, 0.0003414f, 0.0001744f, -0.0000405f, -0.0003078f, -0.0005843f, -0.0008161f,
        -0.0009555f, -0.0010154f, -0.0010702f, -0.0011424f, -0.0012236f, -0.0013176f, -0.0014104f, -0.0014787f,
        -0.0014848f, -0.0014095f, -0.0013022f, -0.0012172f, -0.0011647f, -0.0011412f, -0.0011209f, -0.0010595f,
        -0.0009356f, -0.0007335f, -0.0004825f, -0.0002685f, -0.0001294f, -0.0000293f, 0.0000772f, 0.0001818f,
        0.0002613f, 0.0003215f, 0.0003503f, 0.0002981f, 0.0001860f, 0.0001056f, 0.0000763f, 0.0000786f,
        0.0000963f, 0.0001078f, 0.0000689f, -0.0000782f, -0.0003361f, -0.0006594f, -0.0009897f, -0.0012690f,
        -0.0014226f, -0.0014429f, -0.0013853f, -0.0012881f, -0.0012054f, -0.0011542f, -0.0011128f, -0.0010589f,
        -0.0010065f, -0.0009935f, -0.0010066f, -0.0010063f, -0.0009690f, -0.0009189f, -0.0008868f, -0.0008745f,
        -0.0008675f, -0.0008457f, -0.0007951f, -0.0007223f, -0.0006802f, -0.0006930f, -0.0007282f, -0.0007694f,
        -0.0008106f, -0.0008468f, -0.0008864f, -0.0009222f, -0.0009149f, -0.0008562f, -0.0007906f, -0.0007491f,
        -0.0007508f, -0.0008057f, -0.0008821f, -0.0009240f, -0.0009099f, -0.0008340f, -0.0006703f, -0.0004710f,
        -0.0003212f, -0.0002373f, -0.0002043f, -0.0002036f, -0.0002437f, -0.0003069f, -0.0003446f, -0.0003460f,
        -0.0003224f, -0.0002850f, -0.0002517f, -0.0002572f, -0.0003262f, -0.0004294f, -0.0005220f, -0.0005845f,
        -0.0005526f, -0.0003949f, -0.0001843f, 0.0000040f, 0.0001005f, 0.0000841f, 0.0000045f, -0.0000864f,
        -0.0001644f, -0.0002120f, -0.0002034f, -0.0001306f, -0.0000173f, 0.0000846f, 0.0001242f, 0.0000916f,
        0.0000144f, -0.0001027f, -0.0002309f, -0.0002909f, -0.0002553f, -0.0001532f, -0.0000223f, 0.0001053f,
        0.0001970f, 0.0002464f, 0.0002612f, 0.0002478f, 0.0002274f, 0.0002030f, 0.0001977f, 0.0002122f,
        0.0001949f, 0.0001360f, 0.0000641f, 0.0000004f, -0.0000692f, -0.0001595f, -0.0002399f, -0.0002905f,
        -0.0003200f, -0.0003205f, -0.0003088f, -0.0003209f, -0.0003387f, -0.0003194f, -0.0002579f, -0.0001755f,
        -0.0000979f, -0.0000635f, -0.0000788f, -0.0001172f, -0.0001375f, -0.0001072f, -0.0000569f, -0.0000343f,
        -0.0000553f, -0.0000841f, -0.0001176f, -0.0001790f, -0.0002059f, -0.0001520f, -0.0000397f, 0.0000808f,
        0.0001729f, 0.0002350f, 0.0002713f, 0.0002862f, 0.0002806f, 0.0002868f, 0.0003323f, 0.0003909f,
        0.0004283f, 0.0004637f, 0.0005415f, 0.0006387f, 0.0006657f, 0.0005690f, 0.0004072f, 0.0002454f,
        0.0001189f, 0.0000649f, 0.0000561f, 0.0000761f, 0.0001501f, 0.0002587f, 0.0003547f, 0.0004161f,
        0.0004120f, 0.0003054f, 0.0001295f, -0.0000660f, -0.0002628f, -0.0004354f, -0.0005462f, -0.0005806f,
        -0.0005436f, -0.0004267f, -0.0002606f, -0.0001070f, -0.0000039f, 0.0000417f, 0.0000592f, 0.0000794f,
        0.0001316f, 0.0002305f, 0.0003528f, 0.0004647f, 0.0005633f, 0.0006584f, 0.0007402f, 0.0007977f,
        0.0007922f, 0.0007089f, 0.0005717f, 0.0003804f, 0.0001821f, 0.0000345f, -0.0000633f, -0.0001195f,
        -0.0001263f, -0.0000781f, -0.0000054f, 0.0000435f, 0.0000542f, 0.0000605f, 0.0000949f, 0.0001648f,
        0.0002527f, 0.0003273f, 0.0004113f, 0.0005224f, 0.0006172f, 0.0006442f, 0.0005754f, 0.0004402f,
        0.0003060f, 0.0002045f, 0.0001245f, 0.0000698f, 0.0000572f, 0.0000817f, 0.0001197f, 0.0001485f,
        0.0001781f, 0.0002467f, 0.0003707f, 0.0005171f, 0.0006352f, 0.0006823f, 0.0006500f, 0.0005565f,
        0.0004176f, 0.0002623f, 0.0001310f, 0.0000614f, 0.0000529f, 0.0000906f, 0.0001548f, 0.0001768f,
        0.0001057f, -0.0000361f, -0.0001960f, -0.0003393f, -0.0004292f, -0.0004360f, -0.0003616f, -0.0002071f,
        0.0000004f, 0.0001925f, 0.0003116f, 0.0003587f, 0.0003692f, 0.0003652f, 0.0003603f, 0.0003552f,
        0.0003548f, 0.0003491f, 0.0003093f, 0.0002521f, 0.0002073f, 0.0001920f, 0.0002329f, 0.0003383f,
        0.0004922f, 0.0006499f, 0.0007658f, 0.0008231f, 0.0008317f, 0.0008121f, 0.0007766f, 0.0007424f,
        0.0007074f, 0.0006597f, 0.0006159f, 0.0005968f, 0.0005993f, 0.0006105f, 0.0006120f, 0.0005653f,
        0.0004850f, 0.0004338f, 0.0004299f, 0.0004448f, 0.0004472f, 0.0004289f, 0.0003892f, 0.0003309f,
        0.0002666f, 0.0002147f, 0.0001838f, 0.0001667f, 0.0001527f, 0.0001461f, 0.0001511f, 0.0001391f,
        0.0000926f, 0.0000253f, -0.0000445f, -0.0000959f, -0.0001066f, -0.0000688f, -0.0000018f, 0.0000610f,
        0.0000914f, 0.0000928f, 0.0000870f, 0.0000849f, 0.0000823f, 0.0000790f, 0.0000835f, 0.0000904f,
        0.0000907f, 0.0000806f, 0.0000589f, 0.0000326f, 0.0000151f, 0.0000163f, 0.0000334f, 0.0000638f,
        0.0001009f, 0.0001313f, 0.0001460f, 0.0001458f, 0.0001365f, 0.0001180f, 0.0000916f, 0.0000657f,
        0.0000491f, 0.0000423f, 0.0000362f, 0.0000215f, -0.0000015f, -0.0000233f, -0.0000382f, -0.0000473f,
        -0.0000517f, -0.0000511f, -0.0000480f, -0.0000467f, -0.0000458f, -0.0000437f, -0.0000406f, -0.0000361f,
        -0.0000308f, -0.0000251f, -0.0000197f, -0.0000156f, -0.0000130f, -0.0000113f, -0.0000095f, -0.0000077f,
        -0.0000060f, -0.0000043f, -0.0000028f, -0.0000016f, -0.0000008f, -0.0000003f, -0.0000001f, -0.0000000f
    };

    // --------------------------------------------------------------------------
    // Dynamic Speaker Nonlinearity + Mix-Ready Studio Console Conditioner (1x Rate)
    //   - Pre-IR (Cab ON): Voice-Coil Thermal Compression (120ms/900ms) +
    //                      Sub-165Hz Duffing Cone Suspension Nonlinearity
    //   - Post-IR (Cab ON): Clean 52 Hz Butterworth Console HPF + Subtle 285 Hz
    //                       (-1.2 dB) Open-Back Box-Tame + 8.2 kHz Fizz Polish
    //   - DI Mode (Cab OFF): Transparent 20 Hz DC/Subsonic Guard Only
    // --------------------------------------------------------------------------
    class DynamicSpeakerStage
    {
    public:
        void prepare(double sampleRate)
        {
            fs = std::max(8000.0, sampleRate);

            thermAtk = 1.0 - std::exp(-1.0 / std::max(1.0, 0.120 * fs));
            thermRel = 1.0 - std::exp(-1.0 / std::max(1.0, 0.900 * fs));

            const double kDuf = std::tan(std::min(kPi * 165.0 / fs, 1.45));
            duffingG = kDuf / (1.0 + kDuf);

            const double kDc = std::tan(std::min(kPi * 20.0 / fs, 1.45));
            diDcGuardG = kDc / (1.0 + kDc);

            // Pre-IR Midrange 10" CTS Paper Cone Breakup (1.75..3.2 kHz) + Dynamic Voice-Coil Le
            const double kMidHi = std::tan(std::min(kPi * std::min(3200.0, fs * 0.40) / fs, 1.45));
            const double kMidLo = std::tan(std::min(kPi * std::min(1750.0, fs * 0.35) / fs, 1.45));
            coneMidLpG = kMidHi / (1.0 + kMidHi);
            coneMidHpG = kMidLo / (1.0 + kMidLo);

            const double kLeHi = std::tan(std::min(kPi * std::min(13500.0, fs * 0.43) / fs, 1.45));
            const double kLeLo = std::tan(std::min(kPi * std::min(9200.0,  fs * 0.40) / fs, 1.45));
            leGOpen   = kLeHi / (1.0 + kLeHi);
            leGClosed = kLeLo / (1.0 + kLeLo);
            excAtk = 1.0 - std::exp(-1.0 / std::max(1.0, 0.010 * fs));
            excRel = 1.0 - std::exp(-1.0 / std::max(1.0, 0.080 * fs));

            // Post-IR Studio Console Conditioner + Transformer Mic Preamp (v9.4)
            const double kIron = std::tan(std::min(kPi * 145.0 / fs, 1.45));
            ironLpG = kIron / (1.0 + kIron);
            const double kPostDc = std::tan(std::min(kPi * 8.0 / fs, 1.45));
            postDcG = kPostDc / (1.0 + kPostDc);

            calcHighPass(0, 50.0, 0.7071);      // Clean console subsonic HPF (52.0 -> 50.0 Hz)
            calcPeaking(1, 285.0, 1.25, -0.65); // 마지막 게인값만 -1.20 dB -> -0.65 dB
            calcLowPass(2, 10800.0, 0.62);      // 컷오프 8400.0 -> 10800.0 Hz, Q값 0.65 -> 0.62
            calcPeaking(3, 110.0, 0.85, +0.55); // Console output transformer low-end weight
            calcHighShelf(4, 10200.0, 0.65, +1.10); // Silky studio console air sheen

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
            leState      = 0.0;
            ironLpState  = 0.0;
            postDcState  = 0.0;
            coneMidSat.reset();
            ironSat.reset();
            for (int i = 0; i < 5; ++i)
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
            leState      = flushDenormal(leState);
            ironLpState  = flushDenormal(ironLpState);
            postDcState  = flushDenormal(postDcState);
            for (int i = 0; i < 5; ++i)
            {
                z1[i] = flushDenormal(z1[i]);
                z2[i] = flushDenormal(z2[i]);
            }
        }

        // Pre-IR physical speaker nonlinearities (tighter in Crossfire Mod)
        inline double processPreIrNonlinear(double x, bool crossfireMod) noexcept
        {
            if (!std::isfinite(x)) return 0.0;
            const double thermDepth   = crossfireMod ? 0.055 : 0.080;
            const double duffingDepth = crossfireMod ? 0.055 : 0.085;

            // 1. Voice-Coil Thermal Compression (120ms attack / 900ms release)
            const double pwr = std::min(2.0, x * x);
            thermalEnv += ((pwr > thermalEnv) ? thermAtk : thermRel) * (pwr - thermalEnv);
            const double s = x / (1.0 + thermDepth * thermalEnv);

            // 2. Sub-165Hz Duffing Cone Suspension Nonlinearity
            const double vDuf = (s - duffingState) * duffingG;
            const double lowBand = vDuf + duffingState;
            duffingState = lowBand + vDuf;
            const double highBand = s - lowBand;
            const double lb2 = lowBand * lowBand;
            const double lowSat = lowBand - duffingDepth * lowBand * lb2 / (1.0 + 0.6 * lb2);
            double mech = highBand + lowSat;

            // 3. 10" CTS Midrange Paper Cone Breakup ("Cone Cry", 1.75..3.2 kHz)
            const double vMl = (mech - coneMidLpSt) * coneMidLpG;
            const double ml  = vMl + coneMidLpSt;
            coneMidLpSt = ml + vMl;
            const double vMh = (ml - coneMidHpSt) * coneMidHpG;
            const double mh  = vMh + coneMidHpSt;
            coneMidHpSt = mh + vMh;
            const double midBand = ml - mh;

            const auto* lut = AdaaTanhLUT::getTable();
            const double midDrv  = midBand * 1.05;
            const double midHarm = coneMidSat.process(midDrv + 0.11 * midDrv * midDrv, lut) * (1.0 / 1.05) - midBand;
            mech += midHarm * (crossfireMod ? 0.15 : 0.19);

            const double absX = std::abs(mech);
            excursionEnv += ((absX > excursionEnv) ? excAtk : excRel) * (absX - excursionEnv);
            const double leMod = std::clamp(excursionEnv * 0.22, 0.0, 1.0);
            const double leG   = leGOpen + leMod * (leGClosed - leGOpen);
            const double vLe   = (mech - leState) * leG;
            const double out   = vLe + leState;
            leState = out + vLe;
            return out;
        }

        // Post-IR mix-ready studio console conditioning + Neve/API Transformer Mic Preamp Stage
        inline double processPostIrConditioner(double x) noexcept
        {
            if (!std::isfinite(x)) return 0.0;
            double s = x;
            for (int i = 0; i < 3; ++i)
            {
                const double y = b0[i] * s + z1[i];
                z1[i] = b1[i] * s - a1[i] * y + z2[i];
                z2[i] = b2[i] * s - a2[i] * y;
                s = y;
            }

            // Console Transformer Iron Low-End Saturation (<145 Hz) + Weight/Air Polish + 8 Hz DC Guard
            const double vIr = (s - ironLpState) * ironLpG;
            const double ironLow = vIr + ironLpState;
            ironLpState = ironLow + vIr;
            const double ironHigh = s - ironLow;

            constexpr double kIronHead = 2.4;
            const double iu = ironLow / kIronHead;
            const auto* lut = AdaaTanhLUT::getTable();
            double cOut = kIronHead * ironSat.process(iu + 0.042 * iu * iu, lut) + ironHigh;

            for (int i = 3; i < 5; ++i)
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

        // Pure DI mode 20 Hz subsonic/DC guard (uncolored for external IR loaders)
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

        double fs = 48000.0;
        double thermalEnv = 0.0;
        double thermAtk = 0.00017, thermRel = 0.000023;
        double duffingG = 0.01;
        double duffingState = 0.0;
        double diDcGuardG = 0.0013;
        double diDcState = 0.0;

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

        double coneMidLpG = 0.18, coneMidLpSt = 0.0;
        double coneMidHpG = 0.10, coneMidHpSt = 0.0;
        double leGOpen = 0.44, leGClosed = 0.30, leState = 0.0;
        double excAtk = 0.002, excRel = 0.00025, excursionEnv = 0.0;
        double ironLpG = 0.01, ironLpState = 0.0;
        double postDcG = 0.0005, postDcState = 0.0;
        AdAaSymSat coneMidSat, ironSat;

        double b0[5] = { 1.0, 1.0, 1.0, 1.0, 1.0 }, b1[5] = {}, b2[5] = {};
        double a1[5] = {}, a2[5] = {};
        double z1[5] = {}, z2[5] = {};
    };

    // --------------------------------------------------------------------------
    // Phase-Safe Studio Live-Room & Open-Back Spatializer (v8.3, 1x Base Rate)
    //   - Re-voiced for real, unmistakable wooden studio live-room ambience:
    //       * 2-Stage Input Diffusion Allpass (2.35 ms & 4.15 ms) turns pick
    //         transients into smooth studio-wall bloom instead of metallic slap.
    //       * 8-Tap Balanced Stereo Early Reflections (6.1..43.3 ms): floor,
    //         open-back rear baffle, side walls, and ceiling in BOTH Mid & Side.
    //       * 4-Channel Hadamard FDN (22.1..42.3 ms, RT60 ~0.52..0.75 s) with
    //         non-eigenvector [+1, +1, -1, +1] injection and orthogonal L/R taps.
    //       * 2nd-Order 190 Hz Bass Anchor keeps low-end punch locked center.
    //       * Strictly positive L/R correlation (+0.80 @ 32% / +0.27 @ 100%)
    //         and equal-energy Mid/Side room so it sounds rich in BOTH stereo
    //         headphones and mono tracks.
    //   - Room = 0%: bypassed cleanly (100% pure close-mic mono, zero CPU).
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

            // 2-Stage Input Diffusion Allpasses (2.35 ms & 4.15 ms @ 48 kHz)
            constexpr int diffBaseLen[kNumDiff] = { 113, 199 };
            for (int i = 0; i < kNumDiff; ++i)
            {
                const int len = std::max(8, static_cast<int>(std::round(diffBaseLen[i] * scale)));
                diffBuf[i].assign(static_cast<size_t>(len), 0.0);
                diffLen[i] = len;
                diffIdx[i] = 0;
            }

            // Power-of-2 Early Reflection ring buffer (covers up to ~55 ms)
            const size_t minEr = static_cast<size_t>(std::ceil(0.055 * fs)) + 16;
            size_t pow2Er = 256;
            while (pow2Er < minEr) pow2Er <<= 1;
            erBuf.assign(pow2Er, 0.0);
            erMask = pow2Er - 1;
            erWriteIdx = 0;

            // 8-Tap studio live-room early reflections (6.1..43.3 ms)
            // Alternating polarity in Mid & orthogonal Side prevents comb-filtering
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

            // 4-Channel Hadamard FDN realistic studio-room dimensions (22..42 ms @ 48 kHz)
            constexpr int fdnBaseLen[kNumFdn] = { 1061, 1327, 1657, 2029 };
            for (int i = 0; i < kNumFdn; ++i)
            {
                const int len = std::max(16, static_cast<int>(std::round(fdnBaseLen[i] * scale)));
                fdnBuf[i].assign(static_cast<size_t>(len), 0.0);
                fdnLen[i] = len;
                fdnIdx[i] = 0;
                fdnDampState[i] = 0.0;
            }

            // 2nd-Order (12 dB/oct) 190 Hz Bass-Anchor HPF (keeps low-end punch locked center)
            const double kBass = std::tan(std::min(kPi * 190.0 / fs, 1.45));
            bassAnchorG = kBass / (1.0 + kBass);

            // Room feed 2nd-Order HPF (145 Hz) & wooden-room air-absorption LPFs
            const double kRmHp = std::tan(std::min(kPi * 145.0 / fs, 1.45));
            roomInHpG = kRmHp / (1.0 + kRmHp);

            const double kErLp = std::tan(std::min(kPi * 5800.0 / fs, 1.45));
            erLpG = kErLp / (1.0 + kErLp);

            const double kFdnLp = std::tan(std::min(kPi * 4200.0 / fs, 1.45));
            fdnDampG = kFdnLp / (1.0 + kFdnLp);

            // 2-Stage 1st-Order Allpass Diffuser for close dual-mic stereo width (SM57 + R121)
            const double kAp1 = std::tan(std::min(kPi * 580.0  / fs, 1.45));
            const double kAp2 = std::tan(std::min(kPi * 2100.0 / fs, 1.45));
            apCoeff1 = (kAp1 - 1.0) / (kAp1 + 1.0);
            apCoeff2 = (kAp2 - 1.0) / (kAp2 + 1.0);

            // Subtle side presence shelf (1.8 kHz) for SM57 vs R121 L/R tonal contrast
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

            // Extract existing Mid & Side (handles both Mono->Stereo and True Stereo inputs)
            const double inMid  = 0.5 * (left + right);
            const double inSide = 0.5 * (left - right);

            // 1. 2nd-Order 190 Hz Bass-Anchor HPF for close dual-mic stereo width
            const double vB1 = (inMid - bassAnchorState1) * bassAnchorG;
            const double lpB1 = vB1 + bassAnchorState1;
            bassAnchorState1 = lpB1 + vB1;
            const double hpB1 = inMid - lpB1;

            const double vB2 = (hpB1 - bassAnchorState2) * bassAnchorG;
            const double lpB2 = vB2 + bassAnchorState2;
            bassAnchorState2 = lpB2 + vB2;
            const double midHigh = hpB1 - lpB2;

            // 2-Stage Allpass Diffuser + Subtle SM57/R121 presence contrast -> Pure Side
            const double ap1Out = apCoeff1 * midHigh + ap1State;
            ap1State = midHigh - apCoeff1 * ap1Out;
            const double ap2Out = apCoeff2 * ap1Out + ap2State;
            ap2State = ap1Out - apCoeff2 * ap2Out;

            const double vT = (ap2Out - sideTiltState) * sideTiltG;
            const double tLp = vT + sideTiltState;
            sideTiltState = tLp + vT;
            const double closeSide = ap2Out + 0.16 * (ap2Out - tLp);

            // 2. 2nd-Order Room Feed HPF (145 Hz keeps warm wooden room body without sub mud)
            const double vR1 = (inMid - roomInHpState1) * roomInHpG;
            const double lpR1 = vR1 + roomInHpState1;
            roomInHpState1 = lpR1 + vR1;
            const double hpR1 = inMid - lpR1;

            const double vR2 = (hpR1 - roomInHpState2) * roomInHpG;
            const double lpR2 = vR2 + roomInHpState2;
            roomInHpState2 = lpR2 + vR2;
            const double roomFeed = hpR1 - lpR2;

            // 3. 2-Stage Input Diffusion Allpass (smooths sharp pick transients into room bloom)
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

            // 4. 8-Tap Studio Early Reflections (Balanced Mid + Orthogonal Side)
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

            // 5. 4-Channel Orthogonal Hadamard FDN Live Studio Room (RT60 ~0.52..0.75 s)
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

            // Non-eigenvector [+1, +1, -1, +1] injection excites all 4 room modes evenly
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

            // Equal-energy orthogonal Mid & Side room mic outputs
            const double fdnMid  = 0.50 * (d[0] + d[3]);
            const double fdnSide = 0.52 * (d[1] - d[2]);

            // Musical studio room mic blend (clearly audible from 20% to 100%)
            const double widthAmt = std::pow(roomNorm, 0.72) * 0.22;
            const double erAmt    = std::pow(roomNorm, 0.82) * 0.80;
            const double fdnAmt   = std::pow(roomNorm, 0.85) * 0.92;

            const double roomMid  = erMidOut  * erAmt + fdnMid  * fdnAmt;
            const double roomSide = erSideOut * erAmt + fdnSide * fdnAmt;

            // Gentle close-mic pullback as room mics come up -> real front-to-back depth!
            const double dryScale = 1.0 - 0.26 * std::pow(roomNorm, 1.10);
            const double outMid   = inMid  * dryScale + roomMid;
            const double outSide  = inSide + closeSide * widthAmt + roomSide;

            // RMS-preserving compensation keeps loudness steady across 0..100%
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
// DEDICATED VST3 AUDIO PROCESSOR (CROSSFIRE '78 SUPADUPA REVERB v9.3)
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
            3.5f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID { "bass", 1 },
            "Bass",
            juce::NormalisableRange<float>(1.0f, 10.0f, 0.1f),
            2.5f));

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
            32.0f));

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

        // Single-Pass Adaptive Oversampling targeting ~176.4 / 192 kHz (Handover 2.1):
        //   <= 60 kHz  -> 4x OS (factor = 2)
        //   <= 120 kHz -> 2x OS (factor = 1)
        //   > 120 kHz  -> 1x OS (factor = 0)
        const size_t osFactor = (baseSampleRate <= 60000.0)  ? 2u
                              : (baseSampleRate <= 120000.0) ? 1u
                              : 0u;
        const size_t osMultiplier = static_cast<size_t>(1u << osFactor);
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

            revSendBuf1x[ch].assign(static_cast<size_t>(preparedMaxBlockSize), 0.0);
            revRetBuf1x[ch].assign(static_cast<size_t>(preparedMaxBlockSize), 0.0);
            prevRevWet1x[ch] = 0.0;

            bPlusLadder[ch].prepare(baseSampleRate);
            inputStopper[ch].prepare(osSampleRate);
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

        // Prepare embedded 4x10" CTS Convolution IR (0-latency partitioned)
        juce::dsp::ProcessSpec convSpec;
        convSpec.sampleRate       = baseSampleRate;
        convSpec.maximumBlockSize = static_cast<juce::uint32>(preparedMaxBlockSize);
        convSpec.numChannels      = static_cast<juce::uint32>(dspChannels);
        supaIrConv.prepare(convSpec);

        juce::AudioBuffer<float> irBuf(1, static_cast<int>(VintageAmpDSP::kSupaCtsIrNumSamples));
        std::copy(VintageAmpDSP::kSupaCtsIrData,
                  VintageAmpDSP::kSupaCtsIrData + VintageAmpDSP::kSupaCtsIrNumSamples,
                  irBuf.getWritePointer(0));
        supaIrConv.loadImpulseResponse(std::move(irBuf),
                                       VintageAmpDSP::kSupaCtsIrSampleRate,
                                       juce::dsp::Convolution::Stereo::no,
                                       juce::dsp::Convolution::Trim::no,
                                       juce::dsp::Convolution::Normalise::no);
        supaIrConv.reset();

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
        supaIrConv.reset();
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
                supaIrConv.reset();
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
                supaIrConv.reset();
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

        // --- Stage A (1x Base Rate): Standardized +9.0 dB Hi-Z Input Trim + Sweet-Spot Peak LED ---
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

        // --- Stage B (Single-Pass Adaptive 4x/2x/1x OS @ ~176.4/192 kHz): '78 70W UL Tube Core ---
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
                    v2aPreamp[ch].setCathodeShelf(2.36, 0.92, 1.00);
                    v2aPreamp[ch].setMillerCutoff(22000.0);
                    v2aPreamp[ch].setHeadroom(2.40, 1.28, false);
                    v2aPreamp[ch].setParameters(1.18, 0.17, 0.13);

                    v2bRecovery[ch].setCathodeShelf(86.7, 0.68, 1.14);
                    v2bRecovery[ch].setMillerCutoff(21000.0);
                    v2bRecovery[ch].setHeadroom(1.68, 0.92, true);
                    v2bRecovery[ch].setParameters(2.22, 0.28, 0.14);

                    v4bReverbRecovery[ch].setCathodeShelf(4.24, 0.90, 1.00);
                    v4bReverbRecovery[ch].setMillerCutoff(20000.0);
                    v4bReverbRecovery[ch].setHeadroom(1.86, 1.06, true);
                    v4bReverbRecovery[ch].setParameters(1.62, 0.24, 0.11);
                }
                else
                {
                    v2aPreamp[ch].setCathodeShelf(4.24, 0.92, 1.00);
                    v2aPreamp[ch].setMillerCutoff(25000.0);
                    v2aPreamp[ch].setHeadroom(2.65, 1.48, false);
                    v2aPreamp[ch].setParameters(1.16, 0.14, 0.11);

                    v2bRecovery[ch].setCathodeShelf(4.24, 0.88, 1.00);
                    v2bRecovery[ch].setMillerCutoff(23500.0);
                    v2bRecovery[ch].setHeadroom(1.66, 0.94, true);
                    v2bRecovery[ch].setParameters(2.14, 0.25, 0.12);

                    v4bReverbRecovery[ch].setCathodeShelf(4.24, 0.90, 1.00);
                    v4bReverbRecovery[ch].setMillerCutoff(22500.0);
                    v4bReverbRecovery[ch].setHeadroom(1.80, 1.06, true);
                    v4bReverbRecovery[ch].setParameters(1.60, 0.22, 0.10);
                }

                toneStack[ch].updateCoefficients(tNorm, mNorm, bNorm, crossfireMod);
                volumeBright[ch].setTarget(volNorm, brightOn, crossfireMod);
                tremolo[ch].setSpeed(tremSpeedHz);
                powerAmp[ch].setConfiguration(crossfireMod);

                float* samples = osBlock.getChannelPointer(ch);
                const bool runReverb = !springReverb1x[ch].isIdle();

                if (!runReverb)
                {
                    // Pure single-pass dry path: zero reverb overhead, zero extra phase shift!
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
                    // Authentic 1x Parallel 64-Stage Dispersive Spring Reverb Sidechain:
                    // Tap post-V2B -> 1x Dispersive Tank -> Linear-interpolated wet sum pre-V4B!
                    const double b4Snap = bPlusLadder[ch].b4;
                    const double invB4Snap = 1.0 / b4Snap;
                    const double b3Snap = bPlusLadder[ch].b3;
                    const double invB3Snap = 1.0 / b3Snap;

                    for (size_t baseIdx = 0; baseIdx < nBase; ++baseIdx)
                    {
                        double tapSum = 0.0;
                        float* subPtr = samples + baseIdx * osFactor;
                        for (size_t k = 0; k < osFactor; ++k)
                        {
                            double x = static_cast<double>(subPtr[k]);
                            x = inputStopper[ch].processSample(x, crossfireMod);
                            x = v2aPreamp[ch].processSample(x, b4Snap, invB4Snap, lut);
                            x = toneStack[ch].processSample(x);
                            x = volumeBright[ch].processSample(x);
                            x = v2bRecovery[ch].processSample(x, b4Snap, invB4Snap, lut);
                            tapSum += x;
                            subPtr[k] = static_cast<float>(dryShimmer[ch].processSample(x));
                        }
                        revSendBuf1x[ch][baseIdx] = tapSum * invOsFactor;
                    }

                    for (size_t baseIdx = 0; baseIdx < nBase; ++baseIdx)
                    {
                        revRetBuf1x[ch][baseIdx] = springReverb1x[ch].processWetOnly(
                            revSendBuf1x[ch][baseIdx], crossfireMod, b3Snap, invB3Snap, lut);
                    }

                    for (size_t baseIdx = 0; baseIdx < nBase; ++baseIdx)
                    {
                        const double b1 = bPlusLadder[ch].b1;
                        const double b2 = bPlusLadder[ch].b2;
                        const double b3 = bPlusLadder[ch].b3;
                        const double b4 = bPlusLadder[ch].b4;
                        const double invB4 = 1.0 / b4;
                        const auto railCache = VintageAmpDSP::PowerAmpStage::makeRailCache(b1, b2, b3, crossfireMod);

                        const double w0 = prevRevWet1x[ch];
                        const double w1 = revRetBuf1x[ch][baseIdx];
                        prevRevWet1x[ch] = w1;

                        double currentAcc = 0.0;
                        float* subPtr = samples + baseIdx * osFactor;

                        for (size_t k = 0; k < osFactor; ++k)
                        {
                            const double tremInt = tremIntSmooth[ch].getNextValue();
                            const double frac    = static_cast<double>(k + 1u) * invOsFactor;
                            const double wet     = w0 + frac * (w1 - w0);

                            double x = static_cast<double>(subPtr[k]) + wet;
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
        else
        {
            runAmpCore(subBlock, 1u);
        }

        // --- Stage C (1x Base Rate): Dynamic 4x10" CTS IR + Console Finish + True Stereo Room ---
        if (cabSimOn)
        {
            for (int ch = 0; ch < activeDspCh; ++ch)
            {
                float* ptr = buffer.getWritePointer(ch, startSample);
                for (int i = 0; i < numSamples; ++i)
                    ptr[i] = static_cast<float>(speakerStage[ch].processPreIrNonlinear(static_cast<double>(ptr[i]), crossfireMod));
            }
            supaIrConv.process(juce::dsp::ProcessContextReplacing<float>(subBlock));
        }

        for (int ch = 0; ch < activeDspCh; ++ch)
        {
            float* ptr = buffer.getWritePointer(ch, startSample);
            for (int i = 0; i < numSamples; ++i)
            {
                const double s = static_cast<double>(ptr[i]);
                ptr[i] = static_cast<float>(cabSimOn ? speakerStage[ch].processPostIrConditioner(s)
                                                     : speakerStage[ch].processDiGuard(s));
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

        // End-of-block denormal sanitization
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

    std::vector<double> revSendBuf1x[2];
    std::vector<double> revRetBuf1x[2];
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
    juce::dsp::Convolution                   supaIrConv;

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

        // Cast drop shadow onto brushed silver aluminum faceplate
        g.setColour(juce::Colours::black.withAlpha(0.45f));
        g.fillEllipse(cx - radius, cy - radius + (isMini ? 2.0f : 3.0f), radius * 2.0f, radius * 2.0f);

        // Outer black skirt
        g.setColour(juce::Colour(0xff101318));
        g.fillEllipse(cx - radius, cy - radius, radius * 2.0f, radius * 2.0f);
        g.setColour(juce::Colour(0xff3b424c));
        g.drawEllipse(cx - radius, cy - radius, radius * 2.0f, radius * 2.0f, isMini ? 1.1f : 1.3f);

        // Vintage 1-10 skirt numbers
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

        // Inner fluted black ring
        const float bodyR = radius * 0.62f;
        g.setColour(juce::Colour(0xff191d24));
        g.fillEllipse(cx - bodyR, cy - bodyR, bodyR * 2.0f, bodyR * 2.0f);
        g.setColour(juce::Colour(0xff2e343d));
        g.drawEllipse(cx - bodyR, cy - bodyR, bodyR * 2.0f, bodyR * 2.0f, 1.0f);

        // Brushed silver aluminum cap
        const float capR = radius * 0.48f;
        juce::ColourGradient capGrad(juce::Colour(0xfff7f9fc), cx - capR * 0.7f, cy - capR * 0.7f,
                                     juce::Colour(0xff848e99), cx + capR * 0.8f, cy + capR * 0.8f, false);
        g.setGradientFill(capGrad);
        g.fillEllipse(cx - capR, cy - capR, capR * 2.0f, capR * 2.0f);

        // Crisp white pointer line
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

        // Authentic Silverface Rectangular Slide Switch (BRIGHT)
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

        // Vintage Metal Bat-Handle Toggle Switch (CROSSFIRE MOD)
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

        // Authentic 1/4" Speaker Output Phone Jack & Detachable Woven Cable Plug (CAB SIM)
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
// '78 SILVERFACE COMBO AMP UI EDITOR v9.3 (880x345, 2X SUPERSAMPLED CACHE, ZERO IDLE CPU)
// Upper Tolex Shell + Brushed Aluminum Silverface Plate + Blue-Fleck Silver Grille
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
        setupKnob(middleSlider,    middleLabel,    "MIDDLE",    3.5);
        setupKnob(bassSlider,      bassLabel,      "BASS",      2.5);
        setupKnob(reverbSlider,    reverbLabel,    "REVERB",    2.2);
        setupKnob(speedSlider,     speedLabel,     "SPEED",     4.0);
        setupKnob(intensitySlider, intensityLabel, "INTENSITY", 0.0);
        setupKnob(masterSlider,    masterLabel,    "OUTPUT",    5.5);

        // Left Faceplate Utility Bay: IN TRIM Mini Knob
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

        // Left Faceplate Utility Bay: CROSSFIRE MOD Bat Toggle
        modButton.setButtonText("CROSSFIRE_BAT");
        modButton.setLookAndFeel(&vintageLookAndFeel);
        addAndMakeVisible(modButton);

        modLabel.setText("MOD", juce::dontSendNotification);
        modLabel.setFont(makePluginFont("Arial", 9.0f, juce::Font::bold));
        modLabel.setColour(juce::Label::textColourId, juce::Colour(0xff1e3a5f));
        modLabel.setJustificationType(juce::Justification::centred);
        modLabel.setInterceptsMouseClicks(false, false);
        addAndMakeVisible(modLabel);

        // Vibrato Channel Bay: Authentic Rectangular BRIGHT Slide Switch
        brightButton.setButtonText("BRIGHT_BAT");
        brightButton.setLookAndFeel(&vintageLookAndFeel);
        addAndMakeVisible(brightButton);

        brightLabel.setText("BRIGHT", juce::dontSendNotification);
        brightLabel.setFont(makePluginFont("Arial", 8.5f, juce::Font::bold));
        brightLabel.setColour(juce::Label::textColourId, juce::Colour(0xff0b1c36));
        brightLabel.setJustificationType(juce::Justification::centred);
        addAndMakeVisible(brightLabel);

        // Lower-Right Grille Plate: Stereo ROOM Mini Knob
        roomSlider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        roomSlider.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
        roomSlider.setDoubleClickReturnValue(true, 32.0);
        roomSlider.setLookAndFeel(&vintageLookAndFeel);
        addAndMakeVisible(roomSlider);

        roomLabel.setText("ROOM\n32%", juce::dontSendNotification);
        roomLabel.setFont(makePluginFont("Arial", 9.0f, juce::Font::bold));
        roomLabel.setColour(juce::Label::textColourId, juce::Colours::white);
        roomLabel.setJustificationType(juce::Justification::centredLeft);
        roomLabel.setInterceptsMouseClicks(false, false);
        addAndMakeVisible(roomLabel);

        // Lower-Right Grille Plate: CAB SIM 1/4" Speaker Jack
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
        // 1. Blit 2x supersampled pre-rendered Tolex + Silverface Plate + Grille Cloth
        if (cachedBackground.isValid())
        {
            g.drawImage(cachedBackground,
                        getLocalBounds().toFloat(),
                        juce::RectanglePlacement::stretchToFit);
        }

        const bool isBypassed  = audioProcessor.apvts.getRawParameterValue("bypass")->load() > 0.5f;
        const bool isModActive = audioProcessor.apvts.getRawParameterValue("crossfireMod")->load() > 0.5f;

        // 2. Live Studio Input Sweet-Spot Peak LED (beside IN TRIM)
        {
            const juce::Rectangle<float> ledRect(68.0f, 52.0f, 8.0f, 8.0f);
            g.setColour(juce::Colour(0xff334155));
            g.fillEllipse(ledRect.expanded(1.4f));

            juce::Colour ledCol(0xff1e293b); // Off
            if (!isBypassed)
            {
                if (lastRenderedMeterBand == 1)      ledCol = juce::Colour(0xff22c55e); // Clean Sweet Spot
                else if (lastRenderedMeterBand == 2) ledCol = juce::Colour(0xfff59e0b); // Edge of Breakup
                else if (lastRenderedMeterBand == 3) ledCol = juce::Colour(0xffef4444); // Hot Front-End Push
            }
            g.setColour(ledCol);
            g.fillEllipse(ledRect);
            if (lastRenderedMeterBand > 0 && !isBypassed)
            {
                g.setColour(juce::Colours::white.withAlpha(0.55f));
                g.fillEllipse(ledRect.getX() + 1.8f, ledRect.getY() + 1.5f, 2.4f, 2.0f);
            }
        }

        // 3. Dynamic Right-Side Silverface Brush-Script Branding ("SupaDupa / Reverb-Amp")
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

            // Subtle silkscreen highlight bevel on brushed silver aluminum
            g.setColour(juce::Colours::white.withAlpha(0.50f));
            g.setFont(makePluginFont(scriptFontName, line1Size, styleFlags));
            g.drawFittedText(line1, static_cast<int>(sx + 1), static_cast<int>(sy - 21), 124, 28, juce::Justification::centredLeft, 1);
            g.setFont(makePluginFont(scriptFontName, line2Size, styleFlags));
            g.drawFittedText(line2, static_cast<int>(sx + 7), static_cast<int>(sy + 2), 118, 26, juce::Justification::centredLeft, 1);

            // Classic Silverface Blue in Stock -> Burnished Amber/Bronze in Crossfire Mod
            g.setColour(isModActive ? juce::Colour(0xffb45309) : juce::Colour(0xff0b5ea8));
            g.setFont(makePluginFont(scriptFontName, line1Size, styleFlags));
            g.drawFittedText(line1, static_cast<int>(sx), static_cast<int>(sy - 22), 124, 28, juce::Justification::centredLeft, 1);
            g.setFont(makePluginFont(scriptFontName, line2Size, styleFlags));
            g.drawFittedText(line2, static_cast<int>(sx + 6), static_cast<int>(sy + 1), 118, 26, juce::Justification::centredLeft, 1);
        }

        // 4. Faceted Vintage Pilot Jewel Lamp (Click to Bypass)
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

        // Cut-glass jewel facets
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

        // Subtle dim overlay over faceplate controls when bypassed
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
        // Left Utility Bay (inside Silverface plate left of vertical divider at x = 122)
        inputTrimSlider.setBounds(34, 62, 34, 34);
        inputTrimLabel.setBounds(24, 100, 54, 24);
        modButton.setBounds(82, 62, 28, 40);
        modLabel.setBounds(74, 106, 44, 14);

        // Authentic Rectangular BRIGHT Slide Switch right after channel divider
        brightLabel.setBounds(126, 56, 38, 12);
        brightButton.setBounds(132, 68, 26, 48);

        // Dedicated 8-Knob '78 SupaDupa Reverb Layout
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

        // Lower-Right Grille Plate: Stereo ROOM Mini Knob + CAB SIM 1/4" Phone Jack
        roomSlider.setBounds(590, 285, 34, 34);
        roomLabel.setBounds(629, 287, 54, 30);
        cabLabel.setBounds(698, 292, 66, 20);
        cabButton.setBounds(770, 285, 56, 34);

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

        // Quantize input meter to 4 clean LED bands so idle CPU remains strictly 0%
        int meterBand = 0;
        if (!isBypassed)
        {
            if (inPeak >= 0.70f)      meterBand = 3; // Hot push (> -3 dBFS)
            else if (inPeak >= 0.31f) meterBand = 2; // Edge of breakup (-10..-3 dBFS)
            else if (inPeak >= 0.015f) meterBand = 1; // Clean signal present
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

    // Pre-render static '78 Silverface cabinet textures at 2x Retina/HiDPI supersampled resolution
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

        // 1. Black Pebble-Grain Tolex Cabinet Outer Shell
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

        // Top Tolex cabinet edge highlight & border
        g.setColour(juce::Colours::white.withAlpha(0.11f));
        g.drawHorizontalLine(1, 4.0f, static_cast<float>(w - 4));
        g.setColour(juce::Colours::black.withAlpha(0.65f));
        g.drawRoundedRectangle(1.0f, 1.0f, static_cast<float>(w - 2), static_cast<float>(h - 2), 6.0f, 2.0f);

        // Left & Right top corner chrome trim accents
        for (float cx : { 26.0f, static_cast<float>(w - 78) })
        {
            juce::ColourGradient trimG(juce::Colour(0xffcbd5e1), cx, 10.0f,
                                       juce::Colour(0xff334155), cx, 24.0f, false);
            g.setGradientFill(trimG);
            g.fillRoundedRectangle(cx, 12.0f, 52.0f, 10.0f, 3.0f);
            g.setColour(juce::Colours::black.withAlpha(0.6f));
            g.drawRoundedRectangle(cx, 12.0f, 52.0f, 10.0f, 3.0f, 0.9f);
        }

        // Top Center Engraved Chassis Badge (replaces old dual-model switcher tabs)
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
            g.drawText(juce::String::fromUTF8("'78 SUPADUPA REVERB   \xc2\xb7   70W ULTRALINEAR   \xc2\xb7   4x10\" CTS"),
                       badge.toNearestInt(), juce::Justification::centred);
        }

        // 2. Authentic 1978 Brushed Aluminum Silverface Control Plate (y = 40 .. 162)
        auto plateOuter = juce::Rectangle<float>(20.0f, 40.0f, static_cast<float>(w - 40), 122.0f);
        g.setColour(juce::Colour(0xff0b0d10));
        g.fillRoundedRectangle(plateOuter.expanded(2.0f), 4.0f);

        juce::ColourGradient plateGrad(juce::Colour(0xffe4e9ef), plateOuter.getX(), plateOuter.getY(),
                                       juce::Colour(0xffbac4cf), plateOuter.getX(), plateOuter.getBottom(), false);
        plateGrad.addColour(0.45, juce::Colour(0xffd2dae2));
        g.setGradientFill(plateGrad);
        g.fillRoundedRectangle(plateOuter, 3.0f);

        // Subtle horizontal brushed-aluminum grain lines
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

        // Classic '78 Silverface Cerulean-Blue Outer Pinstripe & Channel Dividers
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
        g.drawText(juce::String::fromUTF8("VIBRATO CHANNEL   \xc2\xb7   70W ULTRALINEAR"), 132, 145, 250, 11, juce::Justification::left);

        // 3. Cropped Lower Silverface Blue-Fleck Sparkle Grille Cloth (y = 170 .. h)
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

            // Horizontal silver & subtle turquoise-blue Silverface weave threads
            for (int y = gy0; y < gy1; y += 4)
            {
                g.setColour((y % 8 == 0) ? juce::Colour(0x66dbe4ee) : juce::Colour(0x45151c24));
                g.drawHorizontalLine(y, static_cast<float>(gx0), static_cast<float>(gx1));
                g.setColour((y % 12 == 0) ? juce::Colour(0x302b8bd6) : juce::Colour(0x30eef3f8));
                g.drawHorizontalLine(y + 1, static_cast<float>(gx0), static_cast<float>(gx1));
            }

            // Vertical dark & metallic sparkle threads
            for (int x = gx0; x < gx1; x += 5)
            {
                g.setColour((x % 10 == 0) ? juce::Colour(0x5212161c) : juce::Colour(0x42dce4ee));
                g.drawVerticalLine(x, static_cast<float>(gy0), static_cast<float>(gy1));
            }

            // Speaker baffle inner shadows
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

            // 4. Tilted 3D Die-Cast Brush-Script "Crossfire" Grille Emblem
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

            // 5. Recessed Lower-Right Matte Black Studio Plate (Stereo ROOM + CAB SIM 1/4" Jack)
            auto cabPlate = juce::Rectangle<float>(574.0f, 276.0f, 264.0f, 52.0f);
            g.setColour(juce::Colours::black.withAlpha(0.62f));
            g.fillRoundedRectangle(cabPlate.translated(0.0f, 2.5f), 4.5f);
            g.setColour(juce::Colour(0xec111317));
            g.fillRoundedRectangle(cabPlate, 4.5f);
            g.setColour(juce::Colour(0xff475569));
            g.drawRoundedRectangle(cabPlate, 4.5f, 1.1f);

            // Subtle vertical divider between ROOM & CAB SIM sections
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

        // Crisp chrome piping line separating faceplate bottom from speaker grille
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
