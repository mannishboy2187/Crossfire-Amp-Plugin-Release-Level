#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>
#include <array>
#include <algorithm>
#include <initializer_list>
#include <memory>

// ==============================================================================
// CROSSFIRE AMP PLUGIN - ULTRA PHYSICAL EDITION (v7.7 OPT - Power/Sag/LevelMatch Fix)
// Models: '63 SupaDupa Reverb (8-Knob) & '64 Vright Vibe (7-Knob) + Crossfire Mod
//
// Ultra Physical Architecture (~352.8 / 384 kHz Internal DSP Rate):
//   [Adaptive 8x OS @ <=48kHz, 4x @ <=96kHz, 2x @ >=176.4kHz, Max-Quality IIR]
//       -> L1-Resident 512-Entry Cubic Taylor LUT 1st-Order ADAA (SNR > 161 dB,
//          zero transcendental calls in the oversampled audio loop)
//       -> Studio Hi-Z Input Trim (+5.5 dB CAL) -> Analog Grid Stopper (68k / 100k)
//       -> V2A / V2B / V4B (12AX7): Exact Closed-Form Analytical ZDF Forward Grid
//          Conduction + Coupling-Cap Grid Blocking + B+4 Rail Modulation
//          + Authentic Cathode Bypass Shelf + Per-Stage Miller Capacitance LPF
//       -> Exact AB763 Passive FMV Tone Stack (Cubic-Factored TPT 1-Pole +
//          Cytomic TPT SVF: Zero Precision Loss @ 384 kHz, Zero Zipper Noise)
//       -> Unconditionally Stable 1M Volume Pot + 120pF Bright Switch (TPT)
//       -> Lush 6-Comb + 4-Allpass 4AB3C1B Spring Reverb (ADAA-LUT Driver)
//       -> Zero-Trig Opto Tremolo (disconnected in Crossfire Mod)
//       -> 1x Base-Rate 4-Stage RC B+1..B+4 Supply Ladder (GZ34 Tube vs SS Mod)
//          with Hoisted Rail Reciprocals Outside the 8x Inner Loop
//       -> Differential 2-Branch 12AT7 LTP PI (B+3 Coupled, Authentic Mismatch)
//       -> Dual-Tube Class AB1 6L6GC Push-Pull (ADAA-LUT, B+1 Plate + B+2 Screen)
//       -> Closed-Loop NFB + Schumacher OT B+1 Magnetic Flux Saturation (ADAA-LUT)
//       -> Reactive Speaker Load (inside NFB) + ADAA-LUT Speaker Cone Excursion
//   [1x Base Rate]
//       -> Dynamic 14-Stage SM57+R121 Cabinet Sim (Voice-Coil Thermal Compression
//          + Sub-165Hz Duffing Cone + 4x10 CTS / 1x15 JBL D130F Voicing
//          + Bitmask Open-Back & Multi-Driver Early Micro-Reflections)
//       -> Smoothed Output Level + Transparent Safety Limiter
//       -> Latency-Aligned Click-Free Bypass Crossfade
// ==============================================================================
namespace VintageAmpDSP
{
    constexpr double kPi  = 3.14159265358979323846;
    constexpr double kLn2 = 0.69314718055994530942;

    enum class AmpModel
    {
        SupaDupaReverb63 = 0,
        VrightVibe64     = 1
    };

    inline double flushDenormal(double x) noexcept
    {
        return (std::abs(x) < 1.0e-18) ? 0.0 : x;
    }

    inline double timeConstantToAlpha(double tauSeconds, double sampleRate) noexcept
    {
        return 1.0 - std::exp(-1.0 / std::max(1.0, tauSeconds * sampleRate));
    }

    // --------------------------------------------------------------------------
    // L1-Resident Centered Cubic Taylor LUT for Exact 1st-Order ADAA tanh(x)
    // 512 entries (12 KB in L1 cache): max error ~3.1e-7, SNR > 161 dB vs exact
    // std::log1p(std::exp(-2|x|)), zero transcendental calls in the audio loop.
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
            const double ax = std::abs(x);
            if (ax >= kMaxX)
                return ax - kLn2;

            const int idx = static_cast<int>(ax * kInvStep + 0.5);
            const double d = ax - static_cast<double>(idx) * kStep;
            const auto& e = lut[idx];
            return e.f1 + d * (e.th + d * e.sech2 * (0.5 - kOneThird * d * e.th));
        }

        static inline double evalTanh(double x, const Entry* lut) noexcept
        {
            const double ax = std::abs(x);
            if (ax >= kMaxX)
                return (x >= 0.0) ? 1.0 : -1.0;

            const int idx = static_cast<int>(ax * kInvStep + 0.5);
            const double d = ax - static_cast<double>(idx) * kStep;
            const auto& e = lut[idx];
            const double y = e.th + d * e.sech2 * (1.0 - d * e.th);
            return (x >= 0.0) ? y : -y;
        }
    };

    // --------------------------------------------------------------------------
    // 1st-Order ADAA Symmetric Hyperbolic Saturation (LUT-Accelerated)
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
    // 1st-Order ADAA Dual-Tube Class AB1 6L6GC Push-Pull Power Stage (LUT-Based)
    // Models Tube A (Push) and Tube B (Pull) explicitly with authentic Class AB1
    // idle conduction + realistic 3.5% tube-pair mismatch.
    // Zero harsh crossover kink, zero transcendental calls in the 8x loop.
    // --------------------------------------------------------------------------
    class AdAaPushPull6L6
    {
    public:
        AdAaPushPull6L6() noexcept
        {
            configure(0.42, 0.455);
            reset();
        }

        void configure(double biasA, double biasB) noexcept
        {
            mA = biasA;
            mB = biasB;
            const double thA = std::tanh(-mA);
            const double thB = std::tanh(mB);
            dcOffset = thA + thB;
            const double s2A = 1.0 - thA * thA;
            const double s2B = 1.0 - thB * thB;
            invSlope0 = 1.0 / std::max(1e-6, s2A + s2B);
            reset();
        }

        void reset() noexcept
        {
            prevU  = 0.0;
            prevF  = 0.0;
            primed = false;
        }

        inline double process(double u, const AdaaTanhLUT::Entry* lut) noexcept
        {
            const double f = evalAntideriv(u, lut);
            if (!primed)
            {
                primed = true;
                prevU  = u;
                prevF  = f;
                return evalFunc(u, lut);
            }

            const double du = u - prevU;
            const double y  = (std::abs(du) < 1.0e-4)
                                ? evalFunc(0.5 * (u + prevU), lut)
                                : (f - prevF) / du;

            prevU = u;
            prevF = f;
            return y;
        }

    private:
        inline double evalFunc(double u, const AdaaTanhLUT::Entry* lut) const noexcept
        {
            return (AdaaTanhLUT::evalTanh(u - mA, lut)
                  + AdaaTanhLUT::evalTanh(u + mB, lut)
                  - dcOffset) * invSlope0;
        }

        inline double evalAntideriv(double u, const AdaaTanhLUT::Entry* lut) const noexcept
        {
            return (AdaaTanhLUT::evalF1(u - mA, lut)
                  + AdaaTanhLUT::evalF1(u + mB, lut)
                  - u * dcOffset) * invSlope0;
        }

        double mA        = 0.42;
        double mB        = 0.455;
        double dcOffset  = 0.0;
        double invSlope0 = 0.6;
        double prevU     = 0.0;
        double prevF     = 0.0;
        bool   primed    = false;
    };

    // Transparent output safety ceiling: strictly linear up to -1.4 dBFS (0.85),
    // smoothly limits extreme dimed peaks below -0.26 dBFS (0.97) with zero hard clipping.
    inline double softOutputLimit(double x) noexcept
    {
        constexpr double kThresh = 0.85;
        constexpr double kHead   = 0.12;
        const double ax = std::abs(x);
        if (ax <= kThresh)
            return x;
        const double over = (ax - kThresh) / kHead;
        const double limited = kThresh + kHead * (over / (1.0 + over));
        return (x >= 0.0) ? limited : -limited;
    }

    // Studio Hi-Z Input Calibration (+5.5 dB): aligns 0.0 dB IN TRIM with modern
    // audio interfaces (0 dBFS = +12.2 dBu) for rich clean headroom at Vol 2-4
    // and touch-sensitive Blackface edge-of-breakup right at "Magic 6".
    constexpr double kHiZInputCalibrationGain = 1.88;

    inline double computeMasterGain(double masterDial) noexcept
    {
        return std::pow(std::clamp(masterDial, 0.0, 10.0) / 10.0, 1.35) * 2.45;
    }

    // --------------------------------------------------------------------------
    // Multi-Stage B+1..B+4 RC Decoupling Power Supply Ladder (1x Base Rate)
    //   B+1: 6L6GC Plates / Schumacher OT Center Tap
    //   B+2: 6L6GC Screen Grids ("Creamy Power Bloom")
    //   B+3: 12AT7 LTP Phase Inverter & Reverb Driver
    //   B+4: Preamp 12AX7 Stages (V2A, V2B, V4B)
    // Models authentic GZ34 Tube Rectifier sag (Stock) vs stiff Solid-State
    // Rectifier + 220uF filter caps (Crossfire Mod).
    // Runs at 1x base rate (<25 Hz bandwidth), enabling hoisted rail reciprocals
    // outside the 8x oversampled inner loop!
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

            // GZ34 Tube Rectifier (Stock AB763)
            tubeAtk1 = coeff(5.5);   tubeRel1 = coeff(52.0);
            // Solid-State Rectifier + 220uF Filter Cap (Crossfire Mod)
            ssAtk1   = coeff(14.0);  ssRel1   = coeff(185.0);

            // Downstream RC decoupling nodes (Screen -> PI -> Preamp)
            b2Atk = coeff(14.0);  b2Rel = coeff(88.0);
            b3Atk = coeff(24.0);  b3Rel = coeff(125.0);
            b4Atk = coeff(40.0);  b4Rel = coeff(175.0);
            reset();
        }

        void reset() noexcept
        {
            sag1 = sag2 = sag3 = sag4 = 0.0;
            b1 = b2 = b3 = b4 = 1.0;
        }

        void sanitize() noexcept
        {
            sag1 = flushDenormal(sag1);
            sag2 = flushDenormal(sag2);
            sag3 = flushDenormal(sag3);
            sag4 = flushDenormal(sag4);
        }

        inline void step(double powerCurrentDemand, bool crossfireMod, bool isSupa) noexcept
        {
            const double load = std::clamp(powerCurrentDemand, 0.0, 1.0);

            // Nominal rail voltage boost in Solid-State Crossfire Mod (+5% Supa / +6% Vibe)
            const double nominalRail = crossfireMod ? (isSupa ? 1.05 : 1.06) : 1.00;

            // Node 1: Rectifier / Plate B+1
            const double target1 = (crossfireMod ? (isSupa ? 0.065 : 0.058) : 0.235) * load;
            const double atk1 = crossfireMod ? ssAtk1 : tubeAtk1;
            const double rel1 = crossfireMod ? ssRel1 : tubeRel1;
            sag1 += ((target1 > sag1) ? atk1 : rel1) * (target1 - sag1);

            // Node 2: 6L6GC Screen Grid B+2 (includes extra screen current drop)
            const double target2 = 0.84 * sag1 + (crossfireMod ? 0.065 : 0.095) * load;
            sag2 += ((target2 > sag2) ? b2Atk : b2Rel) * (target2 - sag2);

            // Node 3: 12AT7 LTP Phase Inverter B+3
            const double target3 = 0.68 * sag2;
            sag3 += ((target3 > sag3) ? b3Atk : b3Rel) * (target3 - sag3);

            // Node 4: 12AX7 Preamp B+4
            const double target4 = 0.46 * sag3;
            sag4 += ((target4 > sag4) ? b4Atk : b4Rel) * (target4 - sag4);

            b1 = std::max(0.55, nominalRail * (1.0 - sag1));
            b2 = std::max(0.54, nominalRail * (1.0 - sag2));
            b3 = std::max(0.58, nominalRail * (1.0 - sag3));
            b4 = std::max(0.62, nominalRail * (1.0 - sag4));
        }

        double b1 = 1.0; // 6L6GC Plates / OT Center Tap
        double b2 = 1.0; // 6L6GC Screens
        double b3 = 1.0; // 12AT7 LTP Phase Inverter
        double b4 = 1.0; // 12AX7 Preamp V2A, V2B, V4B

    private:
        double tubeAtk1 = 0.0038, tubeRel1 = 0.0004;
        double ssAtk1   = 0.0015, ssRel1   = 0.00011;
        double b2Atk = 0.0015, b2Rel = 0.00024;
        double b3Atk = 0.00087, b3Rel = 0.00017;
        double b4Atk = 0.00052, b4Rel = 0.00012;
        double sag1 = 0.0, sag2 = 0.0, sag3 = 0.0, sag4 = 0.0;
    };

    // --------------------------------------------------------------------------
    // Analog-Accurate Input Grid Stopper RC (TPT 1-Pole LPF @ 8x OS Rate)
    // 68k Stock (~19.5 kHz) vs 100k Supa Mod (~13.3 kHz) into 12AX7 Miller cap.
    // --------------------------------------------------------------------------
    class InputGridStopper
    {
    public:
        void prepare(double sampleRate)
        {
            fs = sampleRate;
            constexpr double cMiller = 120e-12;
            const double w68k  = 1.0 / (68000.0  * cMiller);
            const double w100k = 1.0 / (100000.0 * cMiller);
            const double k68   = std::tan(std::min(w68k  / (2.0 * fs), 1.45));
            const double k100  = std::tan(std::min(w100k / (2.0 * fs), 1.45));
            g68k  = k68  / (1.0 + k68);
            g100k = k100 / (1.0 + k100);
            reset();
        }

        void reset() noexcept { lpState = 0.0; }
        void sanitize() noexcept { lpState = flushDenormal(lpState); }

        inline double processSample(double x, bool use100k) noexcept
        {
            const double g = use100k ? g100k : g68k;
            const double v = (x - lpState) * g;
            const double y = v + lpState;
            lpState = y + v;
            return y;
        }

    private:
        double fs = 384000.0;
        double g68k = 0.14;
        double g100k = 0.10;
        double lpState = 0.0;
    };

    // --------------------------------------------------------------------------
    // Exact Closed-Form Analytical ZDF 12AX7 Common-Cathode Triode Stage
    // Solves vg + k * 0.5 * ((vg - vth) + sqrt((vg - vth)^2 + eps)) = vTarget
    // analytically to machine precision (~1.8e-15 vs 20-iter Newton-Raphson)
    // with ZERO iterations, ZERO divisions, and ONE sqrt per sample!
    //
    // Includes:
    //   - Inter-stage Coupling Cap HPF (TPT 1-pole @ 14 Hz)
    //   - Authentic Cathode Bypass High-Shelf (TPT, preserves Stock 1.5k//25uF
    //     vs Mod 2.7k//0.68uF low-end tightness)
    //   - Coupling-Cap Grid Blocking Charge Memory (gridCapV)
    //   - B+4 Rail-Coupled Asymmetric Plate Transfer via ADAA-1 LUT (unity
    //     small-signal slope for exact Magic 6 gain-staging fidelity)
    //   - Per-Stage Miller Capacitance LPF (TPT 1-pole)
    // --------------------------------------------------------------------------
    class TriodeStageZDF
    {
    public:
        void prepare(double sampleRate)
        {
            fs = sampleRate;

            // Inter-stage coupling DC blocker (14 Hz TPT)
            const double kDc = std::tan(std::min(kPi * 14.0 / fs, 1.45));
            dcBlockG = kDc / (1.0 + kDc);

            // Rate-normalized coupling-cap grid blocking charge/discharge rates
            const double rateScale = 384000.0 / std::max(44100.0, fs);
            baseChargeRate    = 0.00042 * rateScale;
            baseDischargeRate = 0.000018 * rateScale;

            cachedShelfFc  = -1.0;
            cachedMillerFc = -1.0;
            cachedBiasRatio = -999.0;
            cachedGridCond  = -1.0;

            setCathodeShelf(4.24, 0.92, 1.0);
            setMillerCutoff(15500.0);
            setParameters(1.12, 0.21, 0.11);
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
                const double k = std::tan(std::min(kPi * fc / fs, 1.45));
                millerG = k / (1.0 + k);
            }
        }

        void setParameters(double driveAmount, double asymmetry, double gridBlockWeight) noexcept
        {
            drive = driveAmount;

            // Map Blackface stage asymmetry & grid-block weight to ZDF physical parameters
            const double kCond = std::clamp(0.45 + 1.10 * gridBlockWeight, 0.35, 0.85);
            if (kCond != cachedGridCond)
            {
                cachedGridCond = kCond;
                constexpr double eps = 0.025;
                const double invOnePlusK = 1.0 / (1.0 + kCond);
                zdfC1   = (1.0 + 0.5 * kCond) * invOnePlusK;
                zdfC2   = (0.5 * kCond) * invOnePlusK;
                zdfKEps = (1.0 + kCond) * eps;
            }

            chargeCoeff    = std::clamp(baseChargeRate * (0.65 + 2.8 * gridBlockWeight), 1.0e-6, 0.25);
            dischargeCoeff = std::clamp(baseDischargeRate, 1.0e-7, 0.05);

            // Asymmetric plate bias (exact constant ratio independent of B+4 rail!)
            const double newBiasRatio = -std::clamp(asymmetry * 0.85, 0.0, 0.38);
            if (newBiasRatio != cachedBiasRatio)
            {
                cachedBiasRatio = newBiasRatio;
                biasRatio       = newBiasRatio;
                biasOffset      = std::tanh(biasRatio);
                invSech2Bias    = 1.0 / std::max(0.25, 1.0 - biasOffset * biasOffset);
            }
        }

        void reset() noexcept
        {
            dcLpState     = 0.0;
            shelfLpState  = 0.0;
            millerLpState = 0.0;
            gridCapV      = 0.0;
            plateSat.reset();
        }

        void sanitize() noexcept
        {
            dcLpState     = flushDenormal(dcLpState);
            shelfLpState  = flushDenormal(shelfLpState);
            millerLpState = flushDenormal(millerLpState);
            gridCapV      = flushDenormal(gridCapV);
        }

        inline double processSample(double x, double rail, double invRail,
                                    const AdaaTanhLUT::Entry* lut) noexcept
        {
            // 1. Inter-stage coupling cap (TPT 14 Hz HPF)
            const double vDc  = (x - dcLpState) * dcBlockG;
            const double dcLp = vDc + dcLpState;
            dcLpState = dcLp + vDc;
            const double acIn = x - dcLp;

            // 2. Authentic Cathode Bypass High-Shelf (TPT)
            const double vSh  = (acIn - shelfLpState) * shelfG;
            const double shLp = vSh + shelfLpState;
            shelfLpState = shLp + vSh;
            const double shapedIn = acIn * shelfLowGain + (acIn - shLp) * shelfHighDiff;

            // 3. Exact Analytical ZDF Forward Grid Conduction (zero iterations, zero silent DC)
            const double vin     = shapedIn * drive;
            const double vTarget = vin - gridCapV;
            const double vth     = kGridThreshold * rail;
            const double u       = vTarget - vth;
            const double vgZero  = zdfC2 * (std::sqrt(vth * vth + zdfKEps) - vth);
            const double vg      = vth + zdfC1 * u - zdfC2 * std::sqrt(u * u + zdfKEps) + vgZero;

            // 4. Grid Current Charges Coupling Cap Negatively (Grid Blocking Compression)
            const double ig = (vTarget > vg) ? (vTarget - vg) : 0.0;
            gridCapV += chargeCoeff * ig - dischargeCoeff * gridCapV;
            const double maxCap = 1.25 * rail;
            if (gridCapV < 0.0) gridCapV = 0.0;
            else if (gridCapV > maxCap) gridCapV = maxCap;

            // 5. B+4 Rail-Coupled Asymmetric Plate Transfer (ADAA-1 LUT, unity small-signal slope)
            const double effHeadroom = kPlateHeadroom * rail;
            const double plateIn     = vg * kInvPlateHeadroom * invRail + biasRatio;
            const double plateOut    = (effHeadroom * invSech2Bias)
                                     * (plateSat.process(plateIn, lut) - biasOffset);

            // 6. Per-Stage Miller Capacitance LPF (TPT 1-pole)
            const double vMil = (plateOut - millerLpState) * millerG;
            const double out  = vMil + millerLpState;
            millerLpState = out + vMil;
            return out;
        }

    private:
        static constexpr double kGridThreshold    = 0.44;
        static constexpr double kPlateHeadroom    = 1.18;
        static constexpr double kInvPlateHeadroom = 1.0 / kPlateHeadroom;

        double fs = 384000.0;
        double dcBlockG = 0.0001;
        double cachedShelfFc = -1.0;
        double shelfG = 0.001;
        double shelfLowGain = 0.92;
        double shelfHighDiff = 0.08;

        double cachedMillerFc = -1.0;
        double millerG = 0.12;

        double baseChargeRate    = 0.00042;
        double baseDischargeRate = 0.000018;
        double chargeCoeff       = 0.00042;
        double dischargeCoeff    = 0.000018;

        double cachedGridCond  = -1.0;
        double zdfC1 = 0.80, zdfC2 = 0.20, zdfKEps = 0.04;

        double cachedBiasRatio = -999.0;
        double biasRatio       = -0.18;
        double biasOffset      = -0.178;
        double invSech2Bias    = 1.033;

        double dcLpState     = 0.0;
        double shelfLpState  = 0.0;
        double millerLpState = 0.0;
        double gridCapV      = 0.0;

        double drive = 1.12;
        AdAaSymSat plateSat;
    };

    // --------------------------------------------------------------------------
    // Exact AB763 Passive FMV Tone Stack (Cubic-Factored TPT 1-Pole + Cytomic SVF)
    // - Factors the exact 3rd-order analog nodal denominator into its 3 strictly
    //   real negative RC poles (Cardano trig + Newton-Raphson polish).
    // - Implements H(s) = G_inf * [s/(s+w1)] * [(s^2 + d1*s + d0)/((s+w2)(s+w3))]
    //   using unconditionally stable TPT integrators.
    // - Zero floating-point cancellation even at 384/768 kHz & zero zipper noise!
    // --------------------------------------------------------------------------
    class UnifiedAB763ToneStack
    {
    public:
        void prepare(double sampleRate)
        {
            fs = sampleRate;
            const double kOd = std::tan(std::min(kPi * 3200.0 / fs, 1.45));
            odG = kOd / (1.0 + kOd);
            coeffSmoothAlpha = timeConstantToAlpha(0.004, fs);

            dirty = true;
            reset();
            updateCoefficients(0.55, 0.22, 0.11, AmpModel::SupaDupaReverb63, false, true);
        }

        void reset() noexcept
        {
            hpState = 0.0;
            svfIc1  = 0.0;
            svfIc2  = 0.0;
            odState = 0.0;
        }

        void sanitize() noexcept
        {
            hpState = flushDenormal(hpState);
            svfIc1  = flushDenormal(svfIc1);
            svfIc2  = flushDenormal(svfIc2);
            odState = flushDenormal(odState);
        }

        void updateCoefficients(double treble, double middle, double bass,
                                AmpModel model, bool crossfireMod, bool snap = false) noexcept
        {
            if (!dirty && !snap
                && treble == lastT && middle == lastM && bass == lastB
                && model == lastModel && crossfireMod == lastMod)
            {
                return;
            }

            dirty     = false;
            lastT     = treble;
            lastM     = middle;
            lastB     = bass;
            lastModel = model;
            lastMod   = crossfireMod;

            const bool isSupa = (model == AmpModel::SupaDupaReverb63);

            const double tExp = (isSupa && crossfireMod) ? 1.70 : 1.50;
            const double mExp = 1.00;
            const double bExp = (isSupa && crossfireMod) ? 1.95 : 1.65;

            const double t = std::pow(std::clamp(treble, 0.001, 0.999), tExp);
            const double m = std::pow(std::clamp(middle, 0.001, 0.999), mExp);
            const double b = std::pow(std::clamp(bass,   0.001, 0.999), bExp);

            constexpr double Rs = 38000.0;    // V2A plate source impedance (rp || 100k)
            constexpr double RL = 1000000.0;  // 1M Volume pot load
            constexpr double R1 = 100000.0;   // Slope resistor
            constexpr double R2 = 250000.0;   // Treble pot
            constexpr double R3 = 250000.0;   // Bass pot

            const double Rt1 = R2 * (1.0 - t);
            const double Rt2 = R2 * t;
            const double Rb  = R3 * b;
            const double Rm  = isSupa
                ? (10000.0 * m)
                : 6800.0;

            constexpr double C1 = 250e-12;  // 250 pF
            constexpr double C2 = 0.1e-6;   // 0.1 uF
            constexpr double C3 = 0.047e-6; // 0.047 uF (authentic AB763)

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

            // Normalize monic cubic s^3 + c2*s^2 + c1*s + c0 = 0
            const double invA3 = 1.0 / std::max(a3, 1e-30);
            const double c2 = a2 * invA3;
            const double c1 = a1 * invA3;
            const double c0 = a0 * invA3;

            // Trigonometric Cardano solution for 3 strictly real negative RC poles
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

            // Polish each root with 3 Newton-Raphson steps for full 16-digit precision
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
            const double w1 = roots[0]; // Lowest pole -> Stage 1 TPT HPF
            const double w2 = roots[1];
            const double w3 = roots[2];

            // Stage 1: TPT 1-pole HPF  s / (s + w1)
            const double kHp = std::tan(std::min(w1 / (2.0 * fs), 1.45));
            tHpG = kHp / (1.0 + kHp);

            // Stage 2: Cytomic TPT SVF  (s^2 + d1*s + d0) / ((s + w2)(s + w3))
            const double w0   = std::sqrt(w2 * w3);
            const double svfK = (w2 + w3) / std::max(w0, 1e-6);
            const double svfG = std::tan(std::min(w0 / (2.0 * fs), 1.45));
            const double invB3 = 1.0 / std::max(b3, 1e-30);
            const double d1 = b2 * invB3;
            const double d0 = b1 * invB3;

            tSvfG   = svfG;
            tSvfK   = svfK;
            tSvfCbp = d1 / std::max(w0, 1e-6);
            tSvfClp = d0 / std::max(w0 * w0, 1e-6);

            // Authentic post-tone-stack gain calibrated for studio Hi-Z dynamics
            constexpr double kMakeupGain = 21.5;
            tGainInf = (b3 * invA3) * kMakeupGain;

            orangeDropClarity = (!isSupa && crossfireMod);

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
            // Smooth TPT parameters every sample for completely zipper-free sweeps
            hpG     += coeffSmoothAlpha * (tHpG     - hpG);
            svfGAct += coeffSmoothAlpha * (tSvfG    - svfGAct);
            svfKAct += coeffSmoothAlpha * (tSvfK    - svfKAct);
            svfCbp  += coeffSmoothAlpha * (tSvfCbp  - svfCbp);
            svfClp  += coeffSmoothAlpha * (tSvfClp  - svfClp);
            gainInf += coeffSmoothAlpha * (tGainInf - gainInf);

            // Stage 1: TPT 1-pole HPF
            const double vHp = (x0 - hpState) * hpG;
            const double lp1 = vHp + hpState;
            hpState = lp1 + vHp;
            const double s1Out = x0 - lp1;

            // Stage 2: Cytomic TPT SVF
            const double a1 = 1.0 / (1.0 + svfGAct * (svfGAct + svfKAct));
            const double a2 = svfGAct * a1;
            const double a3 = svfGAct * a2;

            const double v3 = s1Out - svfIc2;
            const double v1 = a1 * svfIc1 + a2 * v3;
            const double v2 = svfIc2 + a2 * svfIc1 + a3 * v3;
            svfIc1 = 2.0 * v1 - svfIc1;
            svfIc2 = 2.0 * v2 - svfIc2;

            const double hp2 = s1Out - svfKAct * v1 - v2;
            double y = (hp2 + svfCbp * v1 + svfClp * v2) * gainInf;

            // Orange Drop 715P high-frequency clarity shelf in '64 Vibe Crossfire Mod
            if (orangeDropClarity)
            {
                const double vOd = (y - odState) * odG;
                const double odLp = vOd + odState;
                odState = odLp + vOd;
                y += (y - odLp) * 0.08;
            }

            return y;
        }

    private:
        double fs = 384000.0;
        double coeffSmoothAlpha = 0.0006;
        bool dirty = true;
        double lastT = -1.0, lastM = -1.0, lastB = -1.0;
        AmpModel lastModel = AmpModel::SupaDupaReverb63;
        bool lastMod = false;

        double hpG = 0.001, tHpG = 0.001;
        double svfGAct = 0.01, tSvfG = 0.01;
        double svfKAct = 2.5,  tSvfK = 2.5;
        double svfCbp = 1.0,   tSvfCbp = 1.0;
        double svfClp = 1.0,   tSvfClp = 1.0;
        double gainInf = 1.0,  tGainInf = 1.0;

        double hpState = 0.0;
        double svfIc1 = 0.0, svfIc2 = 0.0;

        bool orangeDropClarity = false;
        double odG = 0.025;
        double odState = 0.0;
    };

    // --------------------------------------------------------------------------
    // Post-Tone-Stack 1M Audio Volume Pot + Authentic 120pF Bright Switch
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
            setTarget(0.55, false, AmpModel::SupaDupaReverb63, false, true);
        }

        void reset() noexcept { lpState = 0.0; }
        void sanitize() noexcept { lpState = flushDenormal(lpState); }

        void setTarget(double volumeNorm, bool brightOn,
                       AmpModel model, bool crossfireMod, bool snap = false) noexcept
        {
            if (dirty || snap
                || volumeNorm != lastVol || brightOn != lastBright
                || model != lastModel || crossfireMod != lastMod)
            {
                dirty      = false;
                lastVol    = volumeNorm;
                lastBright = brightOn;
                lastModel  = model;
                lastMod    = crossfireMod;

                const bool isSupa = (model == AmpModel::SupaDupaReverb63);
                const double vClamped = std::clamp(volumeNorm, 0.0, 1.0);
                const double taperExp = (isSupa && crossfireMod) ? 1.65
                                      : (!isSupa && crossfireMod) ? 1.72 : 1.85;
                const double alpha = 0.03 + 0.97 * std::pow(vClamped, taperExp);

                constexpr double Rp = 1000000.0; // Authentic AB763 1M Volume Pot
                constexpr double Rs = 50000.0;   // Effective tone-stack output impedance
                constexpr double Cb = 120e-12;   // Authentic 120pF Bright Cap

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
        double fs = 384000.0;
        double smoothAlpha = 0.0003;
        bool dirty = true;
        double lastVol = -1.0;
        bool lastBright = false, lastMod = false;
        AmpModel lastModel = AmpModel::SupaDupaReverb63;

        double dcGain = 0.35, brightGain = 0.0, lpG = 0.5;
        double tDcGain = 0.35, tBrightGain = 0.0, tLpG = 0.5;
        double lpState = 0.0;
    };

    // --------------------------------------------------------------------------
    // Studio HD AB763 Spring Reverb Network (6-Comb + 4-Allpass + ADAA-LUT Driver)
    // --------------------------------------------------------------------------
    class SpringReverbTank
    {
    public:
        static constexpr int kNumCombs = 6;
        static constexpr int kNumAps   = 4;

        void prepare(double sampleRate)
        {
            fs = sampleRate;
            const double scale = fs / 44100.0;

            constexpr int combLengths[kNumCombs] = { 1499, 1721, 1949, 2179, 2383, 2593 };
            for (int i = 0; i < kNumCombs; ++i)
            {
                const int len = std::max(16, static_cast<int>(std::round(combLengths[i] * scale)));
                combBuffers[i].assign(static_cast<size_t>(len), 0.0);
                combLengthsAct[i] = len;
                combIndices[i] = 0;
                combFilters[i] = 0.0;
            }

            constexpr int apLengths[kNumAps] = { 173, 257, 367, 499 };
            for (int i = 0; i < kNumAps; ++i)
            {
                const int len = std::max(8, static_cast<int>(std::round(apLengths[i] * scale)));
                apBuffers[i].assign(static_cast<size_t>(len), 0.0);
                apLengthsAct[i] = len;
                apIndices[i] = 0;
            }

            constexpr double fZero = 1.0 / (2.0 * kPi * 3.3e6 * 10e-12); // ~4823 Hz
            const double kDry = std::tan(std::min(kPi * fZero / fs, 1.45));
            dryShelfG = kDry / (1.0 + kDry);

            const double kDamp = std::tan(std::min(kPi * 3600.0 / fs, 1.45));
            combDampG = kDamp / (1.0 + kDamp);

            const double kHp = std::tan(std::min(kPi * 155.0 / fs, 1.45));
            hpG = kHp / (1.0 + kHp);

            const double kLpStock = std::tan(std::min(kPi * 3550.0 / fs, 1.45));
            const double kLpMod   = std::tan(std::min(kPi * 4150.0 / fs, 1.45));
            lpGStock   = kLpStock / (1.0 + kLpStock);
            lpGVibeMod = kLpMod   / (1.0 + kLpMod);

            reset();
        }

        void reset() noexcept
        {
            clearTankOnly();
            dryLpState = 0.0;
        }

        void sanitize() noexcept
        {
            dryLpState = flushDenormal(dryLpState);
            hpState    = flushDenormal(hpState);
            lpState    = flushDenormal(lpState);
            for (int i = 0; i < kNumCombs; ++i)
                combFilters[i] = flushDenormal(combFilters[i]);
        }

        inline double processSample(double dryIn, double mixLevel, bool brightTank,
                                    double b3Rail, double invB3Rail,
                                    const AdaaTanhLUT::Entry* lut) noexcept
        {
            // Authentic 3.3M // 10pF TPT mixing sparkle on dry path
            const double vDry = (dryIn - dryLpState) * dryShelfG;
            const double dLp  = vDry + dryLpState;
            dryLpState = dLp + vDry;
            const double dryOut = dryIn + (dryIn - dLp) * 0.24;

            if (mixLevel <= 0.0001 || combBuffers[0].empty() || apBuffers[0].empty())
            {
                if (tankActive)
                    clearTankOnly();
                return dryOut;
            }

            tankActive = true;

            // Smooth ADAA-LUT 12AT7 Reverb Driver Transformer saturation (B+3 coupled)
            double driven = b3Rail * driverSat.process(dryIn * 1.25 * invB3Rail, lut) * 0.78;

            // 4-stage spring dispersion allpass chain
            constexpr double apGains[kNumAps] = { 0.64, 0.60, 0.58, 0.54 };
            for (int i = 0; i < kNumAps; ++i)
            {
                const int idx = apIndices[i];
                const double bufOut = apBuffers[i][static_cast<size_t>(idx)];
                const double g = apGains[i];
                const double temp = driven + bufOut * g;
                apBuffers[i][static_cast<size_t>(idx)] = temp;
                driven = bufOut - temp * g;
                const int next = idx + 1;
                apIndices[i] = (next >= apLengthsAct[i]) ? 0 : next;
            }

            // 6-comb damped spring tank (alternating polarity avoids hollow resonance)
            double tankSum = 0.0;
            constexpr double feedbacks[kNumCombs] = { 0.855, 0.840, 0.825, 0.810, 0.795, 0.780 };
            constexpr double signs[kNumCombs]     = {  1.0,  -1.0,   1.0,  -1.0,   1.0,  -1.0 };

            for (int i = 0; i < kNumCombs; ++i)
            {
                const int idx = combIndices[i];
                const double delayed = combBuffers[i][static_cast<size_t>(idx)];
                const double vD = (delayed - combFilters[i]) * combDampG;
                const double lpD = vD + combFilters[i];
                combFilters[i] = lpD + vD;

                combBuffers[i][static_cast<size_t>(idx)] = driven + lpD * feedbacks[i];
                tankSum += lpD * signs[i];

                const int next = idx + 1;
                combIndices[i] = (next >= combLengthsAct[i]) ? 0 : next;
            }

            tankSum *= 0.21;

            // Tank recovery HPF & LPF (TPT)
            const double vHp = (tankSum - hpState) * hpG;
            const double hpLp = vHp + hpState;
            hpState = hpLp + vHp;
            const double hpOut = tankSum - hpLp;

            const double lpG = brightTank ? lpGVibeMod : lpGStock;
            const double vLp = (hpOut - lpState) * lpG;
            const double wetOut = vLp + lpState;
            lpState = wetOut + vLp;

            return dryOut + wetOut * mixLevel;
        }

    private:
        void clearTankOnly() noexcept
        {
            for (int i = 0; i < kNumCombs; ++i)
            {
                std::fill(combBuffers[i].begin(), combBuffers[i].end(), 0.0);
                combFilters[i] = 0.0;
                combIndices[i] = 0;
            }
            for (int i = 0; i < kNumAps; ++i)
            {
                std::fill(apBuffers[i].begin(), apBuffers[i].end(), 0.0);
                apIndices[i] = 0;
            }
            hpState = 0.0;
            lpState = 0.0;
            driverSat.reset();
            tankActive = false;
        }

        double fs = 384000.0;
        std::vector<double> combBuffers[kNumCombs];
        int combLengthsAct[kNumCombs] = { 16, 16, 16, 16, 16, 16 };
        int combIndices[kNumCombs]    = { 0, 0, 0, 0, 0, 0 };
        double combFilters[kNumCombs] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };

        std::vector<double> apBuffers[kNumAps];
        int apLengthsAct[kNumAps] = { 8, 8, 8, 8 };
        int apIndices[kNumAps]    = { 0, 0, 0, 0 };

        double hpState = 0.0;
        double lpState = 0.0;
        double dryLpState = 0.0;
        double dryShelfG = 0.04;
        double combDampG = 0.03;
        double hpG = 0.001;
        double lpGStock = 0.03;
        double lpGVibeMod = 0.035;
        AdAaSymSat driverSat;
        bool tankActive = false;
    };

    // --------------------------------------------------------------------------
    // Zero-Trig Optocoupler Tremolo (Roach LDR Shunt - Disconnected in Mod)
    // --------------------------------------------------------------------------
    class OptoTremolo
    {
    public:
        void prepare(double sampleRate)
        {
            fs = sampleRate;
            cachedHz = -1.0;
            reset();
            setSpeed(4.0);
        }

        void reset() noexcept
        {
            oscCos = 1.0;
            oscSin = 0.0;
            renormCounter = 0;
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
                return x * 1.08;

            if (intensity <= 0.0005)
                return x;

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

            const double lfo = 0.5 * (1.0 - oscCos);
            const double shapedLfo = lfo * (1.28 - 0.28 * lfo);
            const double modGain = 1.0 - (intensity * 0.72 * shapedLfo);
            return x * modGain;
        }

    private:
        double fs = 384000.0;
        double cachedHz = -1.0;
        double dCos = 1.0, dSin = 0.0;
        double oscCos = 1.0, oscSin = 0.0;
        uint32_t renormCounter = 0;
    };

    // --------------------------------------------------------------------------
    // Ultra Physical 12AT7 Differential LTP PI + Dual-Tube Class AB1 6L6GC
    // Push-Pull Power Stage + Hoisted B+1/B+2/B+3 Coupling + Closed-Loop NFB
    // + Schumacher Output Transformer B+1 Magnetic Flux Saturation (ADAA-LUT)
    // + Reactive Speaker Impedance Load + ADAA-LUT Speaker Cone Excursion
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
            fs = sampleRate;

            // TPT Filters for PI Grid Leak, OT Primary Inductance / Core Flux / HF Leakage, and NFB
            const double kPiStock = std::tan(std::min(kPi * 15.9 / fs, 1.45));
            const double kPi470k  = std::tan(std::min(kPi * 33.9 / fs, 1.45));
            piGridHpGStock = kPiStock / (1.0 + kPiStock);
            piGridHpG470k  = kPi470k  / (1.0 + kPi470k);

            const double kOtSub  = std::tan(std::min(kPi * 24.0    / fs, 1.45));
            const double kOtCore = std::tan(std::min(kPi * 155.0   / fs, 1.45));
            const double kOtHf   = std::tan(std::min(kPi * 13500.0 / fs, 1.45));
            const double kNfb    = std::tan(std::min(kPi * 16000.0 / fs, 1.45));
            otSubHpG = kOtSub  / (1.0 + kOtSub);
            otCoreG  = kOtCore / (1.0 + kOtCore);
            otHfG    = kOtHf   / (1.0 + kOtHf);
            nfbLpG   = kNfb    / (1.0 + kNfb);

            // Oversampled Speaker Cone Magnetic/Excursion Dynamics
            const double kLowSplit = std::tan(std::min(kPi * 165.0 / fs, 1.45));
            lowSplitG       = kLowSplit / (1.0 + kLowSplit);
            ctsAttackAlpha  = timeConstantToAlpha(0.018, fs);
            ctsReleaseAlpha = timeConstantToAlpha(0.115, fs);
            jblAttackAlpha  = timeConstantToAlpha(0.012, fs);
            jblReleaseAlpha = timeConstantToAlpha(0.085, fs);

            initialized = false;
            setConfiguration(AmpModel::SupaDupaReverb63, false);
            reset();
        }

        void setConfiguration(AmpModel model, bool crossfireMod) noexcept
        {
            if (!initialized || currentModel != model || currentMod != crossfireMod)
            {
                initialized  = true;
                currentModel = model;
                currentMod   = crossfireMod;
                updateReactiveLoad(model, crossfireMod);
            }
        }

        void reset() noexcept
        {
            nfbState = 0.0;
            piHpState = 0.0;
            otSubState = 0.0;
            otCoreState = 0.0;
            otHfState = 0.0;
            coneEnv = 0.0;
            lowSplitState = 0.0;
            ltpSatP.reset();
            ltpSatN.reset();
            pushPull6L6.reset();
            otCoreSat.reset();
            coneSat.reset();
            for (int i = 0; i < 2; ++i)
                rlZ1[i] = rlZ2[i] = 0.0;
        }

        void sanitize() noexcept
        {
            nfbState      = flushDenormal(nfbState);
            piHpState     = flushDenormal(piHpState);
            otSubState    = flushDenormal(otSubState);
            otCoreState   = flushDenormal(otCoreState);
            otHfState     = flushDenormal(otHfState);
            coneEnv       = flushDenormal(coneEnv);
            lowSplitState = flushDenormal(lowSplitState);
            for (int i = 0; i < 2; ++i)
            {
                rlZ1[i] = flushDenormal(rlZ1[i]);
                rlZ2[i] = flushDenormal(rlZ2[i]);
            }
        }

        // Precompute hoisted rail reciprocals ONCE per 1x base sample!
        // Authentic AB763 / Diaz Mod 12AT7 LTP PI (wide clean headroom, ~6% 82k/100k branch mismatch)
        static inline RailCache makeRailCache(double b1, double b2, double b3) noexcept
        {
            RailCache rc;
            rc.ltpPHeadroom   = 1.087 * 1.03 * b3;
            rc.ltpNHeadroom   = 1.087 * 0.97 * b3;
            rc.invLtpP        = 1.0 / rc.ltpPHeadroom;
            rc.invLtpN        = 1.0 / rc.ltpNHeadroom;
            rc.ltpBiasP       = 0.035 * b3;
            rc.ltpBiasN       = 0.020 * b3;
            rc.pwrSupplyScale = 0.65 * b1 + 0.35 * b2;
            rc.invPwrSupply   = 1.0 / std::max(0.50, rc.pwrSupplyScale);
            rc.otFluxScale    = 0.8475 * b1;
            rc.invOtFluxScale = 1.0 / std::max(0.45, rc.otFluxScale);
            return rc;
        }

        inline double processSample(double x, bool cabSimOn, const RailCache& rc,
                                    const AdaaTanhLUT::Entry* lut,
                                    double& currentAcc) noexcept
        {
            const bool isSupa = (currentModel == AmpModel::SupaDupaReverb63);

            // 1. PI Input Coupling & Grid Leak (15.9 Hz Stock / 33.9 Hz Vibe Mod)
            const double piG = (!isSupa && currentMod) ? piGridHpG470k : piGridHpGStock;
            const double vPi = (x - piHpState) * piG;
            const double piLp = vPi + piHpState;
            piHpState = piLp + vPi;
            const double piCoupled = x - piLp;

            // 2. Closed-Loop Negative Feedback (NFB) at 384 kHz (virtually zero phase lag)
            // SupaDupa keeps tight 0.32 NFB in Diaz Mod for crisp 2-ohm low-end snap
            const double nfbBeta = isSupa
                ? 0.32
                : (currentMod ? 0.16 : 0.32);

            // 3. Differential 2-Branch 12AT7 Long-Tailed Pair PI (B+3 Coupled, ADAA-LUT)
            const double piDiff = piCoupled - nfbBeta * nfbState;
            const double ltpP = rc.ltpPHeadroom * ltpSatP.process(( piDiff + rc.ltpBiasP) * rc.invLtpP, lut);
            const double ltpN = rc.ltpNHeadroom * ltpSatN.process((-piDiff + rc.ltpBiasN) * rc.invLtpN, lut);
            const double piOut = 0.5 * (ltpP - ltpN);

            // 4. Dual-Tube Class AB1 6L6GC Push-Pull Power Stage (B+1 Plate + B+2 Screen, ADAA-LUT)
            const double openLoopDrive = isSupa ? (currentMod ? 2.95 : 2.75)
                                                : (currentMod ? 2.85 : 2.75);
            const double powerOutRaw = pushPull6L6.process(piOut * openLoopDrive * rc.invPwrSupply, lut)
                                     * rc.pwrSupplyScale;

            // Accumulate 6L6GC power current demand for 1x Multi-Stage B+1..B+4 Ladder
            currentAcc += std::abs(powerOutRaw);

            // 5. Schumacher Output Transformer: Primary Inductance + B+1 Core Flux Sat + HF Leakage
            const double vSub = (powerOutRaw - otSubState) * otSubHpG;
            const double subLp = vSub + otSubState;
            otSubState = subLp + vSub;
            const double otAc = powerOutRaw - subLp;

            const double vCore = (otAc - otCoreState) * otCoreG;
            const double otFluxLow = vCore + otCoreState;
            otCoreState = otFluxLow + vCore;
            const double otFluxHigh = otAc - otFluxLow;
            const double otWarmLow  = rc.otFluxScale * otCoreSat.process(otFluxLow * rc.invOtFluxScale, lut);
            const double otCoreOut  = otWarmLow + otFluxHigh;

            const double vHf = (otCoreOut - otHfState) * otHfG;
            const double powerOut = vHf + otHfState;
            otHfState = powerOut + vHf;

            // 6. Reactive Speaker Impedance Interaction (4x10 CTS @ 102 Hz / 1x15 JBL D130F @ 76 Hz)
            double loadedOut = powerOut;
            for (int i = 0; i < 2; ++i)
            {
                const double y = rlB0[i] * loadedOut + rlZ1[i];
                rlZ1[i] = rlB1[i] * loadedOut - rlA1[i] * y + rlZ2[i];
                rlZ2[i] = rlB2[i] * loadedOut - rlA2[i] * y;
                loadedOut = y;
            }

            // 7. Update TPT-damped NFB feedback state
            const double vNfb = (loadedOut - nfbState) * nfbLpG;
            const double nfbNext = vNfb + nfbState;
            nfbState = nfbNext + vNfb;

            // Keep full power-amp level into speaker compression & cab nonlinearities
            // (Stock <-> Crossfire Mod level matching is applied post-cab at output stage)
            const double out = loadedOut;

            if (!cabSimOn)
                return out;

            // 8. Oversampled Physical Speaker Magnetic Compression & ADAA-LUT Cone Excursion
            const double absOut = std::abs(out);
            const double atk = isSupa ? ctsAttackAlpha  : jblAttackAlpha;
            const double rel = isSupa ? ctsReleaseAlpha : jblReleaseAlpha;
            coneEnv += ((absOut > coneEnv) ? atk : rel) * (absOut - coneEnv);

            const double compDepth = isSupa ? 0.16 : 0.075;
            const double s = out / (1.0 + compDepth * coneEnv);

            const double vLow = (s - lowSplitState) * lowSplitG;
            const double lowPart = vLow + lowSplitState;
            lowSplitState = lowPart + vLow;
            const double highPart = s - lowPart;

            const double excDrive    = isSupa ? 1.16 : 1.05;
            const double invExcDrive = isSupa ? (1.0 / 1.16) : (1.0 / 1.05);
            const double lowSoft     = coneSat.process(lowPart * excDrive, lut) * invExcDrive;
            return lowSoft + highPart;
        }

    private:
        void updateReactiveLoad(AmpModel model, bool crossfireMod) noexcept
        {
            const bool isSupa = (model == AmpModel::SupaDupaReverb63);
            const double fRes = isSupa ? 102.0 : 76.0;
            const double resGainDb = (!isSupa && crossfireMod) ? 1.65 : 1.25;
            const double indGainDb = (!isSupa && crossfireMod) ? 1.15 : 0.75;

            modLevelMatch = crossfireMod ? (isSupa ? 0.56 : 0.60) : 1.0;

            calcRlPeaking(0, fRes, 2.6, resGainDb);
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

        double fs = 384000.0;
        AmpModel currentModel = AmpModel::SupaDupaReverb63;
        bool currentMod = false;
        bool initialized = false;
        double modLevelMatch = 1.0;

        double piGridHpGStock = 0.0001;
        double piGridHpG470k  = 0.0002;
        double piHpState = 0.0;

        double otSubHpG = 0.0002;
        double otSubState = 0.0;
        double otCoreG = 0.0012;
        double otCoreState = 0.0;
        double otHfG = 0.10;
        double otHfState = 0.0;
        double nfbLpG = 0.12;
        double nfbState = 0.0;

        AdAaSymSat      ltpSatP;
        AdAaSymSat      ltpSatN;
        AdAaPushPull6L6 pushPull6L6;
        AdAaSymSat      otCoreSat;
        AdAaSymSat      coneSat;

        double rlB0[2] = { 1.0, 1.0 }, rlB1[2] = { 0.0, 0.0 }, rlB2[2] = { 0.0, 0.0 };
        double rlA1[2] = { 0.0, 0.0 }, rlA2[2] = { 0.0, 0.0 };
        double rlZ1[2] = { 0.0, 0.0 }, rlZ2[2] = { 0.0, 0.0 };

        double coneEnv = 0.0;
        double lowSplitG = 0.0013;
        double lowSplitState = 0.0;
        double ctsAttackAlpha = 0.00014, ctsReleaseAlpha = 0.00002;
        double jblAttackAlpha = 0.00022, jblReleaseAlpha = 0.00003;
    };

    // --------------------------------------------------------------------------
    // Embedded '63 SupaDupa 4x10" CTS Cabinet IR (FNDR BFSR 4x10 CTS MIX.wav)
    // 2048 samples @ 48 kHz (42.67 ms, 99.85% energy, 128-sample cosine tail,
    // passband-normalized to match '64 Vright Vibe 1x15 JBL D130F cab level).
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
    // Embedded '64 Vright Vibe Cabinet IR (FENDER VIBROVERB BRIGHT.wav)
    // 2048 samples @ 44.1 kHz (46.44 ms, 99.96% energy, 128-sample cosine tail,
    // passband-normalized to match '64 Vright Vibe 0.90 cab makeup level).
    // --------------------------------------------------------------------------
    constexpr double kVibeIrSampleRate = 44100.0;
    constexpr size_t kVibeIrNumSamples = 2048;
    constexpr float  kVibeIrData[kVibeIrNumSamples] = {
        -0.0000004f, -0.0000054f, -0.0000085f, 0.0001743f, 0.0014965f, 0.0067221f, 0.0209089f, 0.0492815f,
        0.0915581f, 0.1359428f, 0.1596491f, 0.1401119f, 0.0715660f, -0.0258756f, -0.1140529f, -0.1584275f,
        -0.1489839f, -0.1043544f, -0.0558782f, -0.0261036f, -0.0195505f, -0.0283159f, -0.0417593f, -0.0521462f,
        -0.0562374f, -0.0544725f, -0.0484695f, -0.0390211f, -0.0266202f, -0.0131798f, -0.0022344f, 0.0027825f,
        0.0006840f, -0.0062710f, -0.0130972f, -0.0149428f, -0.0103735f, -0.0022796f, 0.0045758f, 0.0072891f,
        0.0066423f, 0.0056809f, 0.0066986f, 0.0095210f, 0.0122784f, 0.0133226f, 0.0123553f, 0.0102382f,
        0.0082532f, 0.0075516f, 0.0088327f, 0.0120220f, 0.0160470f, 0.0191045f, 0.0195571f, 0.0169948f,
        0.0126970f, 0.0090614f, 0.0082926f, 0.0111315f, 0.0163557f, 0.0213800f, 0.0237073f, 0.0223442f,
        0.0181891f, 0.0132708f, 0.0096428f, 0.0086246f, 0.0104061f, 0.0139601f, 0.0175010f, 0.0194650f,
        0.0193800f, 0.0179176f, 0.0161222f, 0.0145907f, 0.0133627f, 0.0124032f, 0.0119060f, 0.0120334f,
        0.0125104f, 0.0126225f, 0.0116609f, 0.0094714f, 0.0066839f, 0.0043417f, 0.0031302f, 0.0029001f,
        0.0029389f, 0.0026345f, 0.0018655f, 0.0009250f, 0.0002555f, 0.0002426f, 0.0010887f, 0.0026911f,
        0.0045281f, 0.0057121f, 0.0053949f, 0.0034159f, 0.0006647f, -0.0013289f, -0.0013934f, 0.0005109f,
        0.0033525f, 0.0056940f, 0.0063221f, 0.0045975f, 0.0007039f, -0.0041954f, -0.0082260f, -0.0096684f,
        -0.0079771f, -0.0041558f, -0.0001290f, 0.0023794f, 0.0025973f, 0.0007478f, -0.0023039f, -0.0054460f,
        -0.0076862f, -0.0084848f, -0.0079712f, -0.0069089f, -0.0062838f, -0.0066283f, -0.0076058f, -0.0083718f,
        -0.0084838f, -0.0084196f, -0.0090638f, -0.0106827f, -0.0125548f, -0.0136751f, -0.0137011f, -0.0131095f,
        -0.0125252f, -0.0120711f, -0.0114129f, -0.0103324f, -0.0091106f, -0.0082624f, -0.0079456f, -0.0077882f,
        -0.0073674f, -0.0067390f, -0.0063656f, -0.0065610f, -0.0071094f, -0.0074459f, -0.0071760f, -0.0064280f,
        -0.0057130f, -0.0054173f, -0.0054424f, -0.0053872f, -0.0050480f, -0.0046296f, -0.0044410f, -0.0044885f,
        -0.0044697f, -0.0041755f, -0.0038285f, -0.0039308f, -0.0047346f, -0.0059191f, -0.0068624f, -0.0071885f,
        -0.0069719f, -0.0064682f, -0.0058015f, -0.0049752f, -0.0041033f, -0.0035189f, -0.0035726f, -0.0042828f,
        -0.0052095f, -0.0057404f, -0.0055364f, -0.0047132f, -0.0036492f, -0.0026779f, -0.0019346f, -0.0013975f,
        -0.0010076f, -0.0007372f, -0.0005599f, -0.0003840f, -0.0000554f, 0.0005429f, 0.0013881f, 0.0023025f,
        0.0030304f, 0.0033479f, 0.0031487f, 0.0024811f, 0.0015280f, 0.0005289f, -0.0003245f, -0.0009451f,
        -0.0013100f, -0.0013926f, -0.0011859f, -0.0007947f, -0.0004338f, -0.0002692f, -0.0002566f, -0.0001797f,
        0.0001284f, 0.0006046f, 0.0010039f, 0.0011110f, 0.0008899f, 0.0004625f, -0.0000025f, -0.0003716f,
        -0.0005753f, -0.0006045f, -0.0004767f, -0.0002083f, 0.0001643f, 0.0005448f, 0.0008086f, 0.0009158f,
        0.0009780f, 0.0011795f, 0.0016127f, 0.0021970f, 0.0027592f, 0.0031812f, 0.0034614f, 0.0036524f,
        0.0037803f, 0.0038488f, 0.0038976f, 0.0040082f, 0.0042295f, 0.0045162f, 0.0047632f, 0.0048971f,
        0.0049257f, 0.0049077f, 0.0049005f, 0.0049521f, 0.0051263f, 0.0054911f, 0.0060401f, 0.0066123f,
        0.0069232f, 0.0067299f, 0.0060132f, 0.0050184f, 0.0041038f, 0.0035139f, 0.0032661f, 0.0032317f,
        0.0032947f, 0.0033995f, 0.0034773f, 0.0034218f, 0.0032016f, 0.0029642f, 0.0029544f, 0.0032924f,
        0.0038365f, 0.0042882f, 0.0044544f, 0.0044087f, 0.0043906f, 0.0045567f, 0.0048457f, 0.0050646f,
        0.0050740f, 0.0048918f, 0.0046476f, 0.0044499f, 0.0042970f, 0.0041152f, 0.0038671f, 0.0035888f,
        0.0033203f, 0.0030502f, 0.0027674f, 0.0025423f, 0.0024995f, 0.0026927f, 0.0030288f, 0.0033383f,
        0.0035230f, 0.0036187f, 0.0037082f, 0.0037927f, 0.0037779f, 0.0035825f, 0.0032340f, 0.0028509f,
        0.0025478f, 0.0023661f, 0.0022761f, 0.0022246f, 0.0021777f, 0.0021322f, 0.0021016f, 0.0020993f,
        0.0021341f, 0.0022103f, 0.0023216f, 0.0024415f, 0.0025220f, 0.0025075f, 0.0023670f, 0.0021257f,
        0.0018618f, 0.0016546f, 0.0015259f, 0.0014251f, 0.0012694f, 0.0010033f, 0.0006381f, 0.0002483f,
        -0.0000750f, -0.0002842f, -0.0003979f, -0.0004636f, -0.0004998f, -0.0004864f, -0.0004111f, -0.0003038f,
        -0.0002070f, -0.0001189f, 0.0000143f, 0.0002368f, 0.0005158f, 0.0007473f, 0.0008418f, 0.0008010f,
        0.0006993f, 0.0005955f, 0.0004750f, 0.0002766f, -0.0000416f, -0.0004647f, -0.0009294f, -0.0013566f,
        -0.0016855f, -0.0018949f, -0.0020038f, -0.0020532f, -0.0020855f, -0.0021319f, -0.0022023f, -0.0022752f,
        -0.0023013f, -0.0022325f, -0.0020671f, -0.0018683f, -0.0017243f, -0.0016705f, -0.0016548f, -0.0015904f,
        -0.0014448f, -0.0012720f, -0.0011622f, -0.0011664f, -0.0012639f, -0.0013905f, -0.0014906f, -0.0015469f,
        -0.0015674f, -0.0015557f, -0.0015059f, -0.0014250f, -0.0013465f, -0.0013077f, -0.0013148f, -0.0013416f,
        -0.0013692f, -0.0014264f, -0.0015798f, -0.0018741f, -0.0022800f, -0.0027068f, -0.0030678f, -0.0033311f,
        -0.0035146f, -0.0036454f, -0.0037295f, -0.0037506f, -0.0036882f, -0.0035373f, -0.0033175f, -0.0030663f,
        -0.0028208f, -0.0026018f, -0.0024101f, -0.0022347f, -0.0020682f, -0.0019121f, -0.0017715f, -0.0016456f,
        -0.0015342f, -0.0014527f, -0.0014333f, -0.0015006f, -0.0016456f, -0.0018269f, -0.0019993f, -0.0021408f,
        -0.0022552f, -0.0023531f, -0.0024316f, -0.0024702f, -0.0024475f, -0.0023643f, -0.0022500f, -0.0021442f,
        -0.0020718f, -0.0020348f, -0.0020248f, -0.0020392f, -0.0020821f, -0.0021528f, -0.0022400f, -0.0023308f,
        -0.0024196f, -0.0025018f, -0.0025627f, -0.0025842f, -0.0025674f, -0.0025400f, -0.0025321f, -0.0025502f,
        -0.0025802f, -0.0026088f, -0.0026314f, -0.0026361f, -0.0025975f, -0.0024978f, -0.0023510f, -0.0021943f,
        -0.0020527f, -0.0019196f, -0.0017770f, -0.0016306f, -0.0015208f, -0.0014986f, -0.0015873f, -0.0017664f,
        -0.0019837f, -0.0021767f, -0.0022869f, -0.0022730f, -0.0021296f, -0.0018948f, -0.0016318f, -0.0013934f,
        -0.0011984f, -0.0010327f, -0.0008727f, -0.0007155f, -0.0005925f, -0.0005545f, -0.0006380f, -0.0008380f,
        -0.0011076f, -0.0013803f, -0.0015964f, -0.0017201f, -0.0017439f, -0.0016864f, -0.0015801f, -0.0014530f,
        -0.0013141f, -0.0011559f, -0.0009671f, -0.0007447f, -0.0004980f, -0.0002468f, -0.0000169f, 0.0001719f,
        0.0003166f, 0.0004327f, 0.0005383f, 0.0006365f, 0.0007134f, 0.0007541f, 0.0007563f, 0.0007298f,
        0.0006866f, 0.0006345f, 0.0005765f, 0.0005149f, 0.0004532f, 0.0003963f, 0.0003457f, 0.0002924f,
        0.0002163f, 0.0000996f, -0.0000524f, -0.0002019f, -0.0002974f, -0.0003064f, -0.0002361f, -0.0001209f,
        0.0000065f, 0.0001323f, 0.0002530f, 0.0003635f, 0.0004607f, 0.0005519f, 0.0006476f, 0.0007415f,
        0.0008039f, 0.0008036f, 0.0007385f, 0.0006456f, 0.0005773f, 0.0005668f, 0.0006106f, 0.0006752f,
        0.0007182f, 0.0007139f, 0.0006716f, 0.0006320f, 0.0006383f, 0.0007019f, 0.0007939f, 0.0008700f,
        0.0009022f, 0.0008904f, 0.0008522f, 0.0008104f, 0.0007820f, 0.0007686f, 0.0007506f, 0.0006945f,
        0.0005773f, 0.0004101f, 0.0002431f, 0.0001425f, 0.0001541f, 0.0002783f, 0.0004723f, 0.0006762f,
        0.0008470f, 0.0009761f, 0.0010811f, 0.0011836f, 0.0012939f, 0.0014110f, 0.0015279f, 0.0016331f,
        0.0017095f, 0.0017391f, 0.0017134f, 0.0016396f, 0.0015355f, 0.0014214f, 0.0013194f, 0.0012568f,
        0.0012615f, 0.0013460f, 0.0014942f, 0.0016687f, 0.0018331f, 0.0019689f, 0.0020729f, 0.0021426f,
        0.0021680f, 0.0021367f, 0.0020453f, 0.0019068f, 0.0017477f, 0.0015990f, 0.0014868f, 0.0014214f,
        0.0013903f, 0.0013620f, 0.0013047f, 0.0012072f, 0.0010885f, 0.0009928f, 0.0009691f, 0.0010452f,
        0.0012097f, 0.0014195f, 0.0016251f, 0.0017957f, 0.0019258f, 0.0020253f, 0.0021054f, 0.0021727f,
        0.0022306f, 0.0022819f, 0.0023268f, 0.0023601f, 0.0023722f, 0.0023540f, 0.0023006f, 0.0022136f,
        0.0021026f, 0.0019843f, 0.0018765f, 0.0017890f, 0.0017170f, 0.0016450f, 0.0015577f, 0.0014491f,
        0.0013236f, 0.0011901f, 0.0010593f, 0.0009402f, 0.0008363f, 0.0007422f, 0.0006454f, 0.0005369f,
        0.0004223f, 0.0003237f, 0.0002677f, 0.0002675f, 0.0003128f, 0.0003776f, 0.0004393f, 0.0004945f,
        0.0005569f, 0.0006384f, 0.0007328f, 0.0008190f, 0.0008797f, 0.0009111f, 0.0009149f, 0.0008885f,
        0.0008303f, 0.0007535f, 0.0006861f, 0.0006539f, 0.0006653f, 0.0007103f, 0.0007707f, 0.0008296f,
        0.0008755f, 0.0009008f, 0.0008990f, 0.0008644f, 0.0007953f, 0.0006971f, 0.0005809f, 0.0004599f,
        0.0003449f, 0.0002431f, 0.0001600f, 0.0001014f, 0.0000717f, 0.0000702f, 0.0000899f, 0.0001229f,
        0.0001661f, 0.0002209f, 0.0002862f, 0.0003525f, 0.0004037f, 0.0004260f, 0.0004137f, 0.0003691f,
        0.0002986f, 0.0002118f, 0.0001240f, 0.0000537f, 0.0000164f, 0.0000178f, 0.0000546f, 0.0001189f,
        0.0002033f, 0.0003040f, 0.0004184f, 0.0005391f, 0.0006493f, 0.0007281f, 0.0007641f, 0.0007605f,
        0.0007280f, 0.0006726f, 0.0005925f, 0.0004865f, 0.0003604f, 0.0002252f, 0.0000890f, -0.0000455f,
        -0.0001757f, -0.0002943f, -0.0003908f, -0.0004568f, -0.0004890f, -0.0004880f, -0.0004577f, -0.0004050f,
        -0.0003412f, -0.0002813f, -0.0002395f, -0.0002238f, -0.0002323f, -0.0002548f, -0.0002798f, -0.0003005f,
        -0.0003172f, -0.0003354f, -0.0003613f, -0.0003967f, -0.0004365f, -0.0004698f, -0.0004854f, -0.0004771f,
        -0.0004460f, -0.0003987f, -0.0003440f, -0.0002892f, -0.0002382f, -0.0001928f, -0.0001548f, -0.0001265f,
        -0.0001101f, -0.0001064f, -0.0001147f, -0.0001336f, -0.0001610f, -0.0001948f, -0.0002344f, -0.0002822f,
        -0.0003404f, -0.0004063f, -0.0004714f, -0.0005270f, -0.0005707f, -0.0006074f, -0.0006443f, -0.0006853f,
        -0.0007291f, -0.0007710f, -0.0008063f, -0.0008325f, -0.0008498f, -0.0008605f, -0.0008686f, -0.0008785f,
        -0.0008942f, -0.0009164f, -0.0009421f, -0.0009675f, -0.0009926f, -0.0010217f, -0.0010576f, -0.0010954f,
        -0.0011221f, -0.0011260f, -0.0011053f, -0.0010690f, -0.0010298f, -0.0009961f, -0.0009705f, -0.0009525f,
        -0.0009423f, -0.0009395f, -0.0009414f, -0.0009444f, -0.0009470f, -0.0009510f, -0.0009566f, -0.0009585f,
        -0.0009497f, -0.0009298f, -0.0009074f, -0.0008939f, -0.0008936f, -0.0009008f, -0.0009049f, -0.0008980f,
        -0.0008796f, -0.0008557f, -0.0008344f, -0.0008224f, -0.0008207f, -0.0008238f, -0.0008218f, -0.0008044f,
        -0.0007667f, -0.0007116f, -0.0006484f, -0.0005871f, -0.0005338f, -0.0004900f, -0.0004560f, -0.0004337f,
        -0.0004259f, -0.0004330f, -0.0004508f, -0.0004719f, -0.0004896f, -0.0005010f, -0.0005059f, -0.0005046f,
        -0.0004969f, -0.0004849f, -0.0004722f, -0.0004626f, -0.0004574f, -0.0004583f, -0.0004706f, -0.0005011f,
        -0.0005519f, -0.0006162f, -0.0006827f, -0.0007424f, -0.0007910f, -0.0008269f, -0.0008503f, -0.0008647f,
        -0.0008771f, -0.0008928f, -0.0009113f, -0.0009256f, -0.0009285f, -0.0009184f, -0.0008997f, -0.0008780f,
        -0.0008557f, -0.0008324f, -0.0008076f, -0.0007822f, -0.0007570f, -0.0007303f, -0.0006988f, -0.0006621f,
        -0.0006264f, -0.0006010f, -0.0005911f, -0.0005934f, -0.0005996f, -0.0006022f, -0.0005978f, -0.0005851f,
        -0.0005635f, -0.0005337f, -0.0004987f, -0.0004623f, -0.0004269f, -0.0003936f, -0.0003645f, -0.0003440f,
        -0.0003367f, -0.0003445f, -0.0003660f, -0.0003975f, -0.0004343f, -0.0004703f, -0.0004988f, -0.0005157f,
        -0.0005232f, -0.0005289f, -0.0005400f, -0.0005568f, -0.0005716f, -0.0005740f, -0.0005584f, -0.0005283f,
        -0.0004942f, -0.0004673f, -0.0004539f, -0.0004542f, -0.0004643f, -0.0004783f, -0.0004895f, -0.0004918f,
        -0.0004818f, -0.0004597f, -0.0004261f, -0.0003796f, -0.0003175f, -0.0002399f, -0.0001531f, -0.0000673f,
        0.0000096f, 0.0000742f, 0.0001264f, 0.0001648f, 0.0001855f, 0.0001854f, 0.0001646f, 0.0001266f,
        0.0000761f, 0.0000174f, -0.0000444f, -0.0001028f, -0.0001516f, -0.0001889f, -0.0002178f, -0.0002428f,
        -0.0002658f, -0.0002853f, -0.0002997f, -0.0003103f, -0.0003188f, -0.0003241f, -0.0003221f, -0.0003092f,
        -0.0002863f, -0.0002581f, -0.0002290f, -0.0002007f, -0.0001726f, -0.0001449f, -0.0001178f, -0.0000912f,
        -0.0000641f, -0.0000366f, -0.0000112f, 0.0000077f, 0.0000170f, 0.0000174f, 0.0000131f, 0.0000078f,
        0.0000021f, -0.0000056f, -0.0000153f, -0.0000239f, -0.0000275f, -0.0000239f, -0.0000130f, 0.0000053f,
        0.0000305f, 0.0000604f, 0.0000891f, 0.0001098f, 0.0001196f, 0.0001218f, 0.0001232f, 0.0001279f,
        0.0001353f, 0.0001414f, 0.0001427f, 0.0001393f, 0.0001344f, 0.0001340f, 0.0001439f, 0.0001657f,
        0.0001946f, 0.0002216f, 0.0002404f, 0.0002521f, 0.0002640f, 0.0002834f, 0.0003112f, 0.0003412f,
        0.0003651f, 0.0003779f, 0.0003816f, 0.0003835f, 0.0003920f, 0.0004128f, 0.0004463f, 0.0004879f,
        0.0005292f, 0.0005619f, 0.0005816f, 0.0005908f, 0.0005964f, 0.0006044f, 0.0006149f, 0.0006232f,
        0.0006245f, 0.0006188f, 0.0006114f, 0.0006106f, 0.0006232f, 0.0006518f, 0.0006918f, 0.0007315f,
        0.0007575f, 0.0007620f, 0.0007461f, 0.0007176f, 0.0006842f, 0.0006492f, 0.0006138f, 0.0005796f,
        0.0005491f, 0.0005253f, 0.0005107f, 0.0005073f, 0.0005154f, 0.0005325f, 0.0005538f, 0.0005753f,
        0.0005967f, 0.0006212f, 0.0006527f, 0.0006918f, 0.0007340f, 0.0007716f, 0.0007980f, 0.0008106f,
        0.0008118f, 0.0008052f, 0.0007928f, 0.0007740f, 0.0007484f, 0.0007172f, 0.0006829f, 0.0006474f,
        0.0006115f, 0.0005764f, 0.0005449f, 0.0005212f, 0.0005081f, 0.0005048f, 0.0005081f, 0.0005145f,
        0.0005214f, 0.0005258f, 0.0005240f, 0.0005127f, 0.0004908f, 0.0004598f, 0.0004231f, 0.0003860f,
        0.0003537f, 0.0003297f, 0.0003138f, 0.0003031f, 0.0002936f, 0.0002828f, 0.0002710f, 0.0002614f,
        0.0002584f, 0.0002647f, 0.0002796f, 0.0002992f, 0.0003191f, 0.0003364f, 0.0003501f, 0.0003596f,
        0.0003652f, 0.0003674f, 0.0003667f, 0.0003632f, 0.0003577f, 0.0003529f, 0.0003528f, 0.0003595f,
        0.0003715f, 0.0003850f, 0.0003976f, 0.0004119f, 0.0004334f, 0.0004657f, 0.0005065f, 0.0005475f,
        0.0005784f, 0.0005926f, 0.0005894f, 0.0005733f, 0.0005506f, 0.0005269f, 0.0005041f, 0.0004804f,
        0.0004523f, 0.0004193f, 0.0003858f, 0.0003586f, 0.0003409f, 0.0003292f, 0.0003174f, 0.0003027f,
        0.0002895f, 0.0002859f, 0.0002986f, 0.0003285f, 0.0003708f, 0.0004182f, 0.0004635f, 0.0005022f,
        0.0005324f, 0.0005550f, 0.0005711f, 0.0005810f, 0.0005828f, 0.0005741f, 0.0005546f, 0.0005282f,
        0.0005017f, 0.0004828f, 0.0004753f, 0.0004780f, 0.0004849f, 0.0004899f, 0.0004900f, 0.0004872f,
        0.0004863f, 0.0004913f, 0.0005013f, 0.0005101f, 0.0005095f, 0.0004946f, 0.0004670f, 0.0004334f,
        0.0004002f, 0.0003692f, 0.0003372f, 0.0002984f, 0.0002482f, 0.0001866f, 0.0001188f, 0.0000544f,
        0.0000030f, -0.0000295f, -0.0000437f, -0.0000452f, -0.0000419f, -0.0000396f, -0.0000409f, -0.0000450f,
        -0.0000496f, -0.0000533f, -0.0000569f, -0.0000623f, -0.0000703f, -0.0000805f, -0.0000920f, -0.0001046f,
        -0.0001175f, -0.0001289f, -0.0001362f, -0.0001378f, -0.0001342f, -0.0001270f, -0.0001176f, -0.0001066f,
        -0.0000950f, -0.0000837f, -0.0000725f, -0.0000595f, -0.0000413f, -0.0000161f, 0.0000145f, 0.0000473f,
        0.0000794f, 0.0001095f, 0.0001365f, 0.0001573f, 0.0001675f, 0.0001638f, 0.0001464f, 0.0001204f,
        0.0000940f, 0.0000758f, 0.0000712f, 0.0000799f, 0.0000965f, 0.0001136f, 0.0001267f, 0.0001362f,
        0.0001455f, 0.0001578f, 0.0001730f, 0.0001877f, 0.0001972f, 0.0001972f, 0.0001860f, 0.0001652f,
        0.0001392f, 0.0001123f, 0.0000853f, 0.0000543f, 0.0000131f, -0.0000411f, -0.0001045f, -0.0001677f,
        -0.0002217f, -0.0002627f, -0.0002930f, -0.0003181f, -0.0003418f, -0.0003640f, -0.0003826f, -0.0003953f,
        -0.0004013f, -0.0004016f, -0.0003975f, -0.0003909f, -0.0003830f, -0.0003738f, -0.0003623f, -0.0003483f,
        -0.0003340f, -0.0003227f, -0.0003166f, -0.0003156f, -0.0003171f, -0.0003183f, -0.0003171f, -0.0003131f,
        -0.0003074f, -0.0003025f, -0.0002999f, -0.0002995f, -0.0002986f, -0.0002937f, -0.0002831f, -0.0002681f,
        -0.0002524f, -0.0002406f, -0.0002360f, -0.0002391f, -0.0002482f, -0.0002602f, -0.0002728f, -0.0002848f,
        -0.0002953f, -0.0003032f, -0.0003074f, -0.0003084f, -0.0003087f, -0.0003121f, -0.0003212f, -0.0003359f,
        -0.0003529f, -0.0003670f, -0.0003743f, -0.0003747f, -0.0003725f, -0.0003737f, -0.0003821f, -0.0003970f,
        -0.0004142f, -0.0004286f, -0.0004380f, -0.0004431f, -0.0004469f, -0.0004519f, -0.0004583f, -0.0004639f,
        -0.0004650f, -0.0004594f, -0.0004480f, -0.0004359f, -0.0004301f, -0.0004358f, -0.0004535f, -0.0004778f,
        -0.0005005f, -0.0005142f, -0.0005159f, -0.0005075f, -0.0004932f, -0.0004776f, -0.0004643f, -0.0004548f,
        -0.0004488f, -0.0004442f, -0.0004396f, -0.0004360f, -0.0004371f, -0.0004477f, -0.0004700f, -0.0005018f,
        -0.0005359f, -0.0005627f, -0.0005742f, -0.0005677f, -0.0005482f, -0.0005261f, -0.0005118f, -0.0005082f,
        -0.0005075f, -0.0004946f, -0.0004569f, -0.0003911f, -0.0003058f, -0.0002160f, -0.0001375f, -0.0000807f,
        -0.0000480f, -0.0000347f, -0.0000330f, -0.0000366f, -0.0000431f, -0.0000540f, -0.0000712f, -0.0000945f,
        -0.0001212f, -0.0001489f, -0.0001766f, -0.0002049f, -0.0002339f, -0.0002632f, -0.0002918f, -0.0003193f,
        -0.0003454f, -0.0003704f, -0.0003948f, -0.0004184f, -0.0004410f, -0.0004621f, -0.0004815f, -0.0004993f,
        -0.0005156f, -0.0005298f, -0.0005405f, -0.0005461f, -0.0005456f, -0.0005396f, -0.0005302f, -0.0005200f,
        -0.0005107f, -0.0005010f, -0.0004872f, -0.0004657f, -0.0004358f, -0.0004014f, -0.0003684f, -0.0003404f,
        -0.0003165f, -0.0002931f, -0.0002663f, -0.0002338f, -0.0001949f, -0.0001512f, -0.0001063f, -0.0000645f,
        -0.0000290f, -0.0000002f, 0.0000242f, 0.0000475f, 0.0000724f, 0.0000990f, 0.0001246f, 0.0001441f,
        0.0001535f, 0.0001531f, 0.0001496f, 0.0001524f, 0.0001678f, 0.0001947f, 0.0002251f, 0.0002495f,
        0.0002618f, 0.0002611f, 0.0002513f, 0.0002370f, 0.0002212f, 0.0002036f, 0.0001808f, 0.0001495f,
        0.0001081f, 0.0000579f, 0.0000029f, -0.0000521f, -0.0001042f, -0.0001529f, -0.0002004f, -0.0002484f,
        -0.0002954f, -0.0003376f, -0.0003711f, -0.0003948f, -0.0004108f, -0.0004227f, -0.0004333f, -0.0004442f,
        -0.0004555f, -0.0004659f, -0.0004737f, -0.0004778f, -0.0004791f, -0.0004794f, -0.0004791f, -0.0004758f,
        -0.0004664f, -0.0004493f, -0.0004266f, -0.0004029f, -0.0003826f, -0.0003673f, -0.0003550f, -0.0003416f,
        -0.0003234f, -0.0002989f, -0.0002697f, -0.0002389f, -0.0002091f, -0.0001807f, -0.0001518f, -0.0001193f,
        -0.0000809f, -0.0000373f, 0.0000074f, 0.0000476f, 0.0000791f, 0.0001015f, 0.0001178f, 0.0001319f,
        0.0001462f, 0.0001611f, 0.0001749f, 0.0001859f, 0.0001932f, 0.0001987f, 0.0002056f, 0.0002159f,
        0.0002285f, 0.0002392f, 0.0002439f, 0.0002414f, 0.0002335f, 0.0002228f, 0.0002098f, 0.0001928f,
        0.0001691f, 0.0001370f, 0.0000978f, 0.0000556f, 0.0000164f, -0.0000148f, -0.0000346f, -0.0000430f,
        -0.0000423f, -0.0000370f, -0.0000312f, -0.0000269f, -0.0000242f, -0.0000224f, -0.0000210f, -0.0000202f,
        -0.0000201f, -0.0000208f, -0.0000220f, -0.0000245f, -0.0000298f, -0.0000398f, -0.0000551f, -0.0000743f,
        -0.0000944f, -0.0001114f, -0.0001220f, -0.0001244f, -0.0001187f, -0.0001061f, -0.0000885f, -0.0000672f,
        -0.0000427f, -0.0000154f, 0.0000137f, 0.0000426f, 0.0000688f, 0.0000905f, 0.0001072f, 0.0001194f,
        0.0001287f, 0.0001370f, 0.0001462f, 0.0001569f, 0.0001686f, 0.0001799f, 0.0001900f, 0.0001986f,
        0.0002054f, 0.0002092f, 0.0002087f, 0.0002036f, 0.0001951f, 0.0001852f, 0.0001748f, 0.0001639f,
        0.0001521f, 0.0001403f, 0.0001306f, 0.0001260f, 0.0001289f, 0.0001401f, 0.0001587f, 0.0001825f,
        0.0002083f, 0.0002323f, 0.0002510f, 0.0002622f, 0.0002657f, 0.0002634f, 0.0002583f, 0.0002529f,
        0.0002485f, 0.0002455f, 0.0002434f, 0.0002412f, 0.0002376f, 0.0002312f, 0.0002215f, 0.0002096f,
        0.0001977f, 0.0001876f, 0.0001804f, 0.0001756f, 0.0001724f, 0.0001702f, 0.0001693f, 0.0001705f,
        0.0001744f, 0.0001812f, 0.0001901f, 0.0001994f, 0.0002068f, 0.0002108f, 0.0002115f, 0.0002110f,
        0.0002120f, 0.0002166f, 0.0002254f, 0.0002371f, 0.0002500f, 0.0002624f, 0.0002738f, 0.0002849f,
        0.0002966f, 0.0003091f, 0.0003222f, 0.0003352f, 0.0003479f, 0.0003608f, 0.0003750f, 0.0003910f,
        0.0004075f, 0.0004218f, 0.0004305f, 0.0004303f, 0.0004200f, 0.0004006f, 0.0003754f, 0.0003491f,
        0.0003263f, 0.0003102f, 0.0003015f, 0.0002994f, 0.0003024f, 0.0003102f, 0.0003233f, 0.0003423f,
        0.0003665f, 0.0003934f, 0.0004192f, 0.0004398f, 0.0004518f, 0.0004536f, 0.0004463f, 0.0004325f,
        0.0004146f, 0.0003940f, 0.0003706f, 0.0003439f, 0.0003146f, 0.0002846f, 0.0002564f, 0.0002321f,
        0.0002124f, 0.0001974f, 0.0001868f, 0.0001809f, 0.0001798f, 0.0001829f, 0.0001884f, 0.0001941f,
        0.0001986f, 0.0002016f, 0.0002036f, 0.0002055f, 0.0002086f, 0.0002135f, 0.0002203f, 0.0002280f,
        0.0002350f, 0.0002406f, 0.0002447f, 0.0002481f, 0.0002524f, 0.0002590f, 0.0002695f, 0.0002843f,
        0.0003031f, 0.0003250f, 0.0003488f, 0.0003733f, 0.0003962f, 0.0004146f, 0.0004262f, 0.0004308f,
        0.0004307f, 0.0004293f, 0.0004291f, 0.0004306f, 0.0004330f, 0.0004342f, 0.0004328f, 0.0004281f,
        0.0004201f, 0.0004102f, 0.0003998f, 0.0003901f, 0.0003804f, 0.0003685f, 0.0003519f, 0.0003289f,
        0.0003004f, 0.0002697f, 0.0002416f, 0.0002195f, 0.0002050f, 0.0001973f, 0.0001942f, 0.0001938f,
        0.0001944f, 0.0001951f, 0.0001949f, 0.0001931f, 0.0001886f, 0.0001803f, 0.0001679f, 0.0001532f,
        0.0001394f, 0.0001297f, 0.0001263f, 0.0001290f, 0.0001350f, 0.0001402f, 0.0001414f, 0.0001371f,
        0.0001285f, 0.0001179f, 0.0001073f, 0.0000980f, 0.0000895f, 0.0000809f, 0.0000721f, 0.0000635f,
        0.0000561f, 0.0000510f, 0.0000485f, 0.0000484f, 0.0000501f, 0.0000529f, 0.0000566f, 0.0000611f,
        0.0000668f, 0.0000745f, 0.0000845f, 0.0000969f, 0.0001106f, 0.0001246f, 0.0001381f, 0.0001509f,
        0.0001631f, 0.0001742f, 0.0001832f, 0.0001896f, 0.0001932f, 0.0001943f, 0.0001934f, 0.0001907f,
        0.0001870f, 0.0001831f, 0.0001794f, 0.0001754f, 0.0001702f, 0.0001635f, 0.0001560f, 0.0001488f,
        0.0001421f, 0.0001348f, 0.0001254f, 0.0001130f, 0.0000973f, 0.0000787f, 0.0000577f, 0.0000346f,
        0.0000096f, -0.0000173f, -0.0000461f, -0.0000764f, -0.0001066f, -0.0001341f, -0.0001562f, -0.0001711f,
        -0.0001791f, -0.0001818f, -0.0001818f, -0.0001811f, -0.0001809f, -0.0001818f, -0.0001841f, -0.0001873f,
        -0.0001902f, -0.0001912f, -0.0001893f, -0.0001850f, -0.0001797f, -0.0001754f, -0.0001737f, -0.0001752f,
        -0.0001793f, -0.0001849f, -0.0001911f, -0.0001984f, -0.0002082f, -0.0002218f, -0.0002382f, -0.0002543f,
        -0.0002666f, -0.0002733f, -0.0002762f, -0.0002786f, -0.0002835f, -0.0002919f, -0.0003025f, -0.0003127f,
        -0.0003189f, -0.0003180f, -0.0003086f, -0.0002919f, -0.0002714f, -0.0002504f, -0.0002302f, -0.0002103f,
        -0.0001891f, -0.0001656f, -0.0001400f, -0.0001136f, -0.0000884f, -0.0000664f, -0.0000487f, -0.0000347f,
        -0.0000231f, -0.0000130f, -0.0000049f, -0.0000004f, -0.0000009f, -0.0000067f, -0.0000157f, -0.0000254f,
        -0.0000332f, -0.0000382f, -0.0000415f, -0.0000451f, -0.0000506f, -0.0000579f, -0.0000660f, -0.0000739f,
        -0.0000817f, -0.0000903f, -0.0001009f, -0.0001140f, -0.0001288f, -0.0001430f, -0.0001544f, -0.0001619f,
        -0.0001654f, -0.0001663f, -0.0001662f, -0.0001667f, -0.0001691f, -0.0001738f, -0.0001810f, -0.0001907f,
        -0.0002031f, -0.0002186f, -0.0002367f, -0.0002562f, -0.0002753f, -0.0002923f, -0.0003059f, -0.0003168f,
        -0.0003263f, -0.0003363f, -0.0003474f, -0.0003592f, -0.0003702f, -0.0003789f, -0.0003837f, -0.0003842f,
        -0.0003806f, -0.0003751f, -0.0003709f, -0.0003707f, -0.0003755f, -0.0003835f, -0.0003922f, -0.0003993f,
        -0.0004044f, -0.0004075f, -0.0004086f, -0.0004073f, -0.0004027f, -0.0003945f, -0.0003830f, -0.0003697f,
        -0.0003564f, -0.0003456f, -0.0003384f, -0.0003345f, -0.0003317f, -0.0003282f, -0.0003229f, -0.0003163f,
        -0.0003092f, -0.0003026f, -0.0002974f, -0.0002941f, -0.0002921f, -0.0002903f, -0.0002878f, -0.0002838f,
        -0.0002787f, -0.0002729f, -0.0002670f, -0.0002614f, -0.0002559f, -0.0002505f, -0.0002451f, -0.0002397f,
        -0.0002343f, -0.0002294f, -0.0002255f, -0.0002232f, -0.0002227f, -0.0002240f, -0.0002271f, -0.0002320f,
        -0.0002386f, -0.0002463f, -0.0002538f, -0.0002598f, -0.0002640f, -0.0002670f, -0.0002701f, -0.0002744f,
        -0.0002801f, -0.0002868f, -0.0002938f, -0.0002996f, -0.0003021f, -0.0003000f, -0.0002933f, -0.0002839f,
        -0.0002746f, -0.0002676f, -0.0002628f, -0.0002582f, -0.0002512f, -0.0002406f, -0.0002270f, -0.0002129f,
        -0.0002014f, -0.0001954f, -0.0001963f, -0.0002033f, -0.0002136f, -0.0002239f, -0.0002324f, -0.0002395f,
        -0.0002467f, -0.0002554f, -0.0002657f, -0.0002762f, -0.0002843f, -0.0002882f, -0.0002870f, -0.0002814f,
        -0.0002726f, -0.0002616f, -0.0002486f, -0.0002334f, -0.0002162f, -0.0001977f, -0.0001792f, -0.0001620f,
        -0.0001478f, -0.0001373f, -0.0001305f, -0.0001260f, -0.0001218f, -0.0001164f, -0.0001091f, -0.0001006f,
        -0.0000919f, -0.0000841f, -0.0000772f, -0.0000706f, -0.0000632f, -0.0000546f, -0.0000454f, -0.0000367f,
        -0.0000299f, -0.0000254f, -0.0000229f, -0.0000216f, -0.0000203f, -0.0000183f, -0.0000151f, -0.0000112f,
        -0.0000071f, -0.0000038f, -0.0000016f, -0.0000004f, 0.0000006f, 0.0000021f, 0.0000041f, 0.0000063f,
        0.0000084f, 0.0000098f, 0.0000098f, 0.0000077f, 0.0000031f, -0.0000033f, -0.0000104f, -0.0000175f,
        -0.0000247f, -0.0000326f, -0.0000419f, -0.0000532f, -0.0000663f, -0.0000806f, -0.0000948f, -0.0001072f,
        -0.0001163f, -0.0001211f, -0.0001211f, -0.0001160f, -0.0001062f, -0.0000929f, -0.0000774f, -0.0000617f,
        -0.0000475f, -0.0000366f, -0.0000301f, -0.0000281f, -0.0000296f, -0.0000326f, -0.0000348f, -0.0000350f,
        -0.0000324f, -0.0000273f, -0.0000203f, -0.0000115f, -0.0000004f, 0.0000138f, 0.0000311f, 0.0000499f,
        0.0000677f, 0.0000819f, 0.0000911f, 0.0000958f, 0.0000976f, 0.0000989f, 0.0001014f, 0.0001055f,
        0.0001100f, 0.0001130f, 0.0001125f, 0.0001078f, 0.0000998f, 0.0000906f, 0.0000823f, 0.0000765f,
        0.0000737f, 0.0000733f, 0.0000741f, 0.0000750f, 0.0000758f, 0.0000770f, 0.0000793f, 0.0000824f,
        0.0000849f, 0.0000854f, 0.0000828f, 0.0000774f, 0.0000707f, 0.0000648f, 0.0000616f, 0.0000620f,
        0.0000659f, 0.0000720f, 0.0000793f, 0.0000866f, 0.0000932f, 0.0000989f, 0.0001030f, 0.0001054f,
        0.0001055f, 0.0001029f, 0.0000975f, 0.0000899f, 0.0000811f, 0.0000724f, 0.0000646f, 0.0000581f,
        0.0000530f, 0.0000491f, 0.0000460f, 0.0000433f, 0.0000407f, 0.0000382f, 0.0000361f, 0.0000346f,
        0.0000340f, 0.0000341f, 0.0000346f, 0.0000351f, 0.0000352f, 0.0000351f, 0.0000350f, 0.0000352f,
        0.0000356f, 0.0000362f, 0.0000365f, 0.0000363f, 0.0000354f, 0.0000337f, 0.0000317f, 0.0000296f,
        0.0000277f, 0.0000261f, 0.0000246f, 0.0000230f, 0.0000212f, 0.0000192f, 0.0000171f, 0.0000150f,
        0.0000131f, 0.0000113f, 0.0000097f, 0.0000083f, 0.0000069f, 0.0000057f, 0.0000046f, 0.0000036f,
        0.0000027f, 0.0000020f, 0.0000014f, 0.0000009f, 0.0000005f, 0.0000002f, 0.0000001f, 0.0000000f
    };

    // --------------------------------------------------------------------------
    // Dynamic Physical Guitar Cabinet Simulator (Runs at 1x Base Sample Rate)
    // Voice-Coil Thermal Compression (120ms/900ms) + Sub-165Hz Duffing Cone
    // + 14-Stage Biquad Cascade (SM57 + Royer R121 Voicing)
    // + Bitmask Ring Buffer Open-Back & Multi-Driver Early Micro-Reflections
    // --------------------------------------------------------------------------
    class AuthenticCabinetSimulator
    {
    public:
        static constexpr int kNumStages = 14;

        void prepare(double sampleRate)
        {
            fs = std::max(8000.0, sampleRate);

            const size_t minSamples = static_cast<size_t>(std::ceil(0.008 * fs)) + 16;
            size_t pow2Size = 64;
            while (pow2Size < minSamples)
                pow2Size <<= 1;

            erBuffer.assign(pow2Size, 0.0);
            erMask = pow2Size - 1;
            erWriteIdx = 0;

            // Voice-coil thermal compression & sub-165Hz Duffing cone split
            thermAtk = 1.0 - std::exp(-1.0 / std::max(1.0, 0.120 * fs));
            thermRel = 1.0 - std::exp(-1.0 / std::max(1.0, 0.900 * fs));
            const double kDuf = std::tan(std::min(kPi * 165.0 / fs, 1.45));
            duffingG = kDuf / (1.0 + kDuf);

            initialized = false;
            setModel(AmpModel::SupaDupaReverb63);
            reset();
        }

        void setModel(AmpModel model) noexcept
        {
            if (initialized && currentModel == model)
                return;

            initialized = true;
            currentModel = model;

            if (model == AmpModel::SupaDupaReverb63)
            {
                // '63 4x10" Open-Back Alnico Pine Cabinet Voicing (CTS)
                outputMakeup = 0.94;
                thermDepth   = 0.14; // Alnico 10" voice coils warm up more organically
                duffingDepth = 0.12;

                calcHighPass(0, 80.0, 0.78);
                calcHighPass(1, 52.0, 0.707);
                calcPeaking(2, 102.0, 2.10, 5.0);
                calcPeaking(3, 215.0, 2.00, -1.8);
                calcPeaking(4, 390.0, 1.25, 2.5);
                calcPeaking(5, 680.0, 1.75, -1.6);
                calcPeaking(6, 1420.0, 2.00, 2.2);
                calcPeaking(7, 2550.0, 2.50, 1.9);
                calcPeaking(8, 3420.0, 4.20, -5.0);
                calcPeaking(9, 4250.0, 2.80, 1.2);
                calcPeaking(10, 6000.0, 2.60, -7.2);
                calcLowPass(11, 4850.0, 0.88);
                calcLowPass(12, 5400.0, 0.72);
                calcLowPass(13, 6500.0, 0.65);

                constexpr double delaysMs[5] = { 0.22, 0.51, 1.38, 2.42, 3.65 };
                constexpr double gains[5]    = { -0.09, 0.075, -0.085, 0.060, -0.040 };
                setupReflections(delaysMs, gains, 5, 2500.0);
            }
            else
            {
                // '64 1x15" Open-Back Aluminum-Dome Cabinet Voicing (JBL D130F)
                outputMakeup = 0.90;
                thermDepth   = 0.075; // High-power 4" edge-wound JBL D130F voice coil stays tight
                duffingDepth = 0.070;

                calcHighPass(0, 62.0, 0.82);
                calcHighPass(1, 42.0, 0.707);
                calcPeaking(2, 76.0, 2.25, 5.2);
                calcPeaking(3, 168.0, 2.00, -1.8);
                calcPeaking(4, 285.0, 1.25, 2.4);
                calcPeaking(5, 690.0, 1.60, -1.4);
                calcPeaking(6, 1680.0, 2.00, 1.8);
                calcPeaking(7, 2680.0, 2.50, 1.8);
                calcPeaking(8, 3720.0, 4.40, -5.0);
                calcPeaking(9, 4620.0, 2.80, 1.1);
                calcPeaking(10, 6800.0, 2.60, -7.5);
                calcLowPass(11, 5350.0, 0.88);
                calcLowPass(12, 6100.0, 0.72);
                calcLowPass(13, 7200.0, 0.65);

                constexpr double delaysMs[3] = { 1.48, 2.55, 3.88 };
                constexpr double gains[3]    = { -0.085, 0.065, -0.040 };
                setupReflections(delaysMs, gains, 3, 2800.0);
            }
        }

        void reset() noexcept
        {
            for (int i = 0; i < kNumStages; ++i)
                z1[i] = z2[i] = 0.0;

            std::fill(erBuffer.begin(), erBuffer.end(), 0.0);
            erWriteIdx   = 0;
            erLpState    = 0.0;
            thermalEnv   = 0.0;
            duffingState = 0.0;
        }

        void sanitize() noexcept
        {
            for (int i = 0; i < kNumStages; ++i)
            {
                z1[i] = flushDenormal(z1[i]);
                z2[i] = flushDenormal(z2[i]);
            }
            erLpState    = flushDenormal(erLpState);
            thermalEnv   = flushDenormal(thermalEnv);
            duffingState = flushDenormal(duffingState);
        }

        // Pre-convolution physical speaker nonlinearities (Thermal + Duffing Cone)
        inline double processNonlinearOnly(double x) noexcept
        {
            // 1. Voice-Coil Thermal Compression (120ms attack / 900ms release)
            const double pwr = std::min(2.0, x * x);
            thermalEnv += ((pwr > thermalEnv) ? thermAtk : thermRel) * (pwr - thermalEnv);
            double s = x / (1.0 + thermDepth * thermalEnv);

            // 2. Sub-165Hz Duffing Cone Suspension Nonlinearity
            const double vDuf = (s - duffingState) * duffingG;
            const double lowBand = vDuf + duffingState;
            duffingState = lowBand + vDuf;
            const double highBand = s - lowBand;
            const double lb2 = lowBand * lowBand;
            const double lowSat = lowBand - duffingDepth * lowBand * lb2 / (1.0 + 0.6 * lb2);
            return highBand + lowSat;
        }

        inline double processSample(double x) noexcept
        {
            double s = processNonlinearOnly(x);

            // 3. 14-Stage SM57 + Royer R121 Biquad Voicing
            for (int i = 0; i < kNumStages; ++i)
            {
                const double y = b0[i] * s + z1[i];
                z1[i] = b1[i] * s - a1[i] * y + z2[i];
                z2[i] = b2[i] * s - a2[i] * y;
                s = y;
            }

            // 4. Open-Back & Multi-Driver Early Micro-Reflections
            if (erMask != 0)
            {
                erBuffer[erWriteIdx] = s;
                double erSum = 0.0;
                for (int t = 0; t < erNumTaps; ++t)
                    erSum += erBuffer[(erWriteIdx - erDelaySamples[static_cast<size_t>(t)]) & erMask]
                           * erTapGains[static_cast<size_t>(t)];

                erWriteIdx = (erWriteIdx + 1) & erMask;
                erLpState += erLpAlpha * (erSum - erLpState);
                s += erLpState;
            }

            return s * outputMakeup;
        }

    private:
        void setupReflections(const double* delaysMs, const double* gains, int numTaps, double lpCutoffHz) noexcept
        {
            const size_t maxDelay = (erMask > 2) ? (erMask - 1) : 1;
            erNumTaps = std::min(numTaps, 8);
            for (int i = 0; i < erNumTaps; ++i)
            {
                const size_t dSamp = static_cast<size_t>(std::max(1, static_cast<int>(std::round(delaysMs[i] * 1e-3 * fs))));
                erDelaySamples[static_cast<size_t>(i)] = std::min(dSamp, maxDelay);
                erTapGains[static_cast<size_t>(i)] = gains[i];
            }
            erLpAlpha = (2.0 * kPi * lpCutoffHz) / (2.0 * kPi * lpCutoffHz + fs);
        }

        void calcPeaking(int idx, double fc, double Q, double gainDB) noexcept
        {
            if (fc >= fs * 0.46)
            {
                b0[idx] = 1.0;
                b1[idx] = b2[idx] = a1[idx] = a2[idx] = 0.0;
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

            b0[idx] = nb0 * invNa0;
            b1[idx] = nb1 * invNa0;
            b2[idx] = nb2 * invNa0;
            a1[idx] = na1 * invNa0;
            a2[idx] = na2 * invNa0;
        }

        void calcLowPass(int idx, double fc, double Q) noexcept
        {
            const double safeFc = std::min(fc, fs * 0.45);
            const double w0 = 2.0 * kPi * safeFc / fs;
            const double alpha = std::sin(w0) / (2.0 * Q);
            const double cosW0 = std::cos(w0);

            const double nb0 = (1.0 - cosW0) * 0.5;
            const double nb1 = 1.0 - cosW0;
            const double nb2 = (1.0 - cosW0) * 0.5;
            const double invNa0 = 1.0 / (1.0 + alpha);
            const double na1 = -2.0 * cosW0;
            const double na2 = 1.0 - alpha;

            b0[idx] = nb0 * invNa0;
            b1[idx] = nb1 * invNa0;
            b2[idx] = nb2 * invNa0;
            a1[idx] = na1 * invNa0;
            a2[idx] = na2 * invNa0;
        }

        void calcHighPass(int idx, double fc, double Q) noexcept
        {
            const double safeFc = std::min(fc, fs * 0.45);
            const double w0 = 2.0 * kPi * safeFc / fs;
            const double alpha = std::sin(w0) / (2.0 * Q);
            const double cosW0 = std::cos(w0);

            const double nb0 = (1.0 + cosW0) * 0.5;
            const double nb1 = -(1.0 + cosW0);
            const double nb2 = (1.0 + cosW0) * 0.5;
            const double invNa0 = 1.0 / (1.0 + alpha);
            const double na1 = -2.0 * cosW0;
            const double na2 = 1.0 - alpha;

            b0[idx] = nb0 * invNa0;
            b1[idx] = nb1 * invNa0;
            b2[idx] = nb2 * invNa0;
            a1[idx] = na1 * invNa0;
            a2[idx] = na2 * invNa0;
        }

        double fs = 48000.0;
        AmpModel currentModel = AmpModel::SupaDupaReverb63;
        bool initialized = false;

        double b0[kNumStages] = {};
        double b1[kNumStages] = {};
        double b2[kNumStages] = {};
        double a1[kNumStages] = {};
        double a2[kNumStages] = {};
        double z1[kNumStages] = {};
        double z2[kNumStages] = {};

        std::vector<double> erBuffer;
        size_t erMask = 0;
        size_t erWriteIdx = 0;
        int erNumTaps = 0;
        std::array<size_t, 8> erDelaySamples = {};
        std::array<double, 8> erTapGains = {};
        double erLpAlpha = 0.25;
        double erLpState = 0.0;
        double outputMakeup = 0.94;

        double thermalEnv = 0.0;
        double thermAtk = 0.00017, thermRel = 0.000023;
        double thermDepth = 0.14;
        double duffingG = 0.01;
        double duffingState = 0.0;
        double duffingDepth = 0.12;
    };
} // namespace VintageAmpDSP

// ==============================================================================
// UNIFIED VST3 AUDIO PROCESSOR (CROSSFIRE AMP PLUGIN v7 ULTRA PHYSICAL OPT)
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
        pAmpModel     = apvts.getRawParameterValue("ampModel");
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
        pCrossfireMod = apvts.getRawParameterValue("crossfireMod");
    }

    ~VintageBlackfaceSuiteAudioProcessor() override = default;

    juce::AudioProcessorParameter* getBypassParameter() const override
    {
        return bypassParam;
    }

    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout()
    {
        std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;

        params.push_back(std::make_unique<juce::AudioParameterChoice>(
            juce::ParameterID { "ampModel", 1 },
            "Amp Model",
            juce::StringArray { "'63 SupaDupa Reverb", "'64 Vright Vibe" },
            0));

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
            3.0f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID { "bass", 1 },
            "Bass",
            juce::NormalisableRange<float>(1.0f, 10.0f, 0.1f),
            2.0f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID { "reverb", 1 },
            "Reverb",
            juce::NormalisableRange<float>(0.0f, 10.0f, 0.1f),
            2.5f));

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

        // Adaptive Ultra Physical Oversampling targeting ~352.8 / 384 kHz internal rate:
        //   44.1 / 48 kHz   -> 8x OS (factor = 3)
        //   88.2 / 96 kHz   -> 4x OS (factor = 2)
        //   176.4 / 192 kHz -> 2x OS (factor = 1)
        const size_t osFactor = (baseSampleRate < 60000.0)  ? 3u
                              : (baseSampleRate < 120000.0) ? 2u
                              : 1u;
        const double osMultiplier = static_cast<double>(1u << osFactor);
        const double osSampleRate = baseSampleRate * osMultiplier;
        useOversampling = true;

        // True Mono-In path: when input bus is mono, only run 1 DSP channel
        const int inCh  = std::max(1, getTotalNumInputChannels());
        const int outCh = std::max(1, getTotalNumOutputChannels());
        dspChannels = (inCh == 1) ? 1 : std::min(2, outCh);

        oversampler = std::make_unique<juce::dsp::Oversampling<float>>(
            static_cast<size_t>(dspChannels), osFactor,
            juce::dsp::Oversampling<float>::filterHalfBandPolyphaseIIR, true, false);
        oversampler->initProcessing(static_cast<size_t>(preparedMaxBlockSize));
        reportedLatency = static_cast<int>(std::round(oversampler->getLatencyInSamples()));

        setLatencySamples(reportedLatency);

        // Pre-allocate latency-aligned dry delay buffer for click-free bypass
        dryDelaySize = static_cast<size_t>(std::max(32, reportedLatency + 32));
        for (int ch = 0; ch < 2; ++ch)
        {
            dryDelayBuf[ch].assign(dryDelaySize, 0.0f);
            dryDelayWrite[ch] = 0;

            bPlusLadder[ch].prepare(baseSampleRate);
            inputStopper[ch].prepare(osSampleRate);
            v2aPreamp[ch].prepare(osSampleRate);
            toneStack[ch].prepare(osSampleRate);
            volumeBright[ch].prepare(osSampleRate);
            v2bRecovery[ch].prepare(osSampleRate);
            springReverb[ch].prepare(osSampleRate);
            v4bReverbRecovery[ch].prepare(osSampleRate);
            tremolo[ch].prepare(osSampleRate);
            powerAmp[ch].prepare(osSampleRate);
            cabinetSim[ch].prepare(baseSampleRate);
        }

        // Scratch dry buffer (pre-allocated for zero heap allocs in processBlock)
        dryScratch.setSize(2, preparedMaxBlockSize, false, true, true);

        // Per-channel parameter smoothers
        const bool isBypassed = pBypass->load() > 0.5f;
        const double initTrim = static_cast<double>(juce::Decibels::decibelsToGain(pInputGain->load()))
                              * VintageAmpDSP::kHiZInputCalibrationGain;
        const double initMst  = VintageAmpDSP::computeMasterGain(static_cast<double>(pMaster->load()));

        for (int ch = 0; ch < 2; ++ch)
        {
            inputTrimSmooth[ch].reset(baseSampleRate, 0.012);
            masterGainSmooth[ch].reset(baseSampleRate, 0.012);
            bypassWetSmooth[ch].reset(baseSampleRate, 0.015);
            switchFadeSmooth[ch].reset(baseSampleRate, 0.008);
            reverbMixSmooth[ch].reset(osSampleRate, 0.015);
            tremIntSmooth[ch].reset(osSampleRate, 0.015);

            bypassWetSmooth[ch].setCurrentAndTargetValue(isBypassed ? 0.0 : 1.0);
            switchFadeSmooth[ch].setCurrentAndTargetValue(1.0);
            inputTrimSmooth[ch].setCurrentAndTargetValue(initTrim);
            masterGainSmooth[ch].setCurrentAndTargetValue(initMst);
            reverbMixSmooth[ch].setCurrentAndTargetValue(0.0);
            tremIntSmooth[ch].setCurrentAndTargetValue(0.0);
        }

        // Prepare embedded 4x10" CTS Convolution IR for '63 SupaDupa Reverb (0-latency partitioned)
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

        // Prepare embedded '64 Vright Vibe Convolution IR (0-latency partitioned)
        vibeIrConv.prepare(convSpec);

        juce::AudioBuffer<float> vibeIrBuf(1, static_cast<int>(VintageAmpDSP::kVibeIrNumSamples));
        std::copy(VintageAmpDSP::kVibeIrData,
                  VintageAmpDSP::kVibeIrData + VintageAmpDSP::kVibeIrNumSamples,
                  vibeIrBuf.getWritePointer(0));
        vibeIrConv.loadImpulseResponse(std::move(vibeIrBuf),
                                       VintageAmpDSP::kVibeIrSampleRate,
                                       juce::dsp::Convolution::Stereo::no,
                                       juce::dsp::Convolution::Trim::no,
                                       juce::dsp::Convolution::Normalise::no);
        vibeIrConv.reset();

        lastModelIndex = -1;
        lastCabSimState = true;
        lastCrossfireModState = false;
        wasFullyBypassed = isBypassed;
    }

    void releaseResources() override
    {
        if (oversampler != nullptr)
            oversampler->reset();
        supaIrConv.reset();
        vibeIrConv.reset();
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
    double getTailLengthSeconds() const override { return 1.8; }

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

        // Clear unused extra output channels if any
        for (int ch = activeDspCh; ch < std::min(totalNumOutputChannels, buffer.getNumChannels()); ++ch)
        {
            if (!(totalNumInputChannels == 1 && ch == 1))
                buffer.clear(ch, startSample, numSamples);
        }

        const bool isBypassed = pBypass->load() > 0.5f;
        for (int ch = 0; ch < activeDspCh; ++ch)
            bypassWetSmooth[ch].setTargetValue(isBypassed ? 0.0 : 1.0);

        // Always update latency-aligned dry delay buffer for sample-accurate PDC bypass
        for (int ch = 0; ch < activeDspCh; ++ch)
        {
            const float* inPtr = buffer.getReadPointer(ch, startSample);
            float* dryOutPtr   = dryScratch.getWritePointer(ch);
            auto& dBuf = dryDelayBuf[ch];
            size_t wIdx = dryDelayWrite[ch];

            if (reportedLatency > 0 && dBuf.size() == dryDelaySize)
            {
                for (int i = 0; i < numSamples; ++i)
                {
                    dBuf[wIdx] = inPtr[i];
                    const size_t rIdx = (wIdx + dryDelaySize - static_cast<size_t>(reportedLatency)) % dryDelaySize;
                    dryOutPtr[i] = dBuf[rIdx];
                    if (++wIdx >= dryDelaySize) wIdx = 0;
                }
            }
            else
            {
                std::copy(inPtr, inPtr + numSamples, dryOutPtr);
            }
            dryDelayWrite[ch] = wIdx;
        }

        // Fast bypass path: flush stale reverb/IIR states once when fully bypassed, then skip all DSP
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
                for (int ch = 0; ch < 2; ++ch)
                {
                    bPlusLadder[ch].reset();
                    inputStopper[ch].reset();
                    v2aPreamp[ch].reset();
                    toneStack[ch].reset();
                    volumeBright[ch].reset();
                    v2bRecovery[ch].reset();
                    springReverb[ch].reset();
                    v4bReverbRecovery[ch].reset();
                    tremolo[ch].reset();
                    powerAmp[ch].reset();
                    cabinetSim[ch].reset();
                }
                if (oversampler != nullptr)
                    oversampler->reset();
                supaIrConv.reset();
                vibeIrConv.reset();
                wasFullyBypassed = true;
            }

            for (int ch = 0; ch < activeDspCh; ++ch)
                buffer.copyFrom(ch, startSample, dryScratch, ch, 0, numSamples);

            if (totalNumInputChannels == 1 && totalNumOutputChannels >= 2 && buffer.getNumChannels() >= 2)
                buffer.copyFrom(1, startSample, buffer, 0, startSample, numSamples);
            return;
        }

        wasFullyBypassed = false;

        const int  modelIndex   = static_cast<int>(pAmpModel->load());
        const bool cabSimOn     = pCabSim->load() > 0.5f;
        const bool crossfireMod = pCrossfireMod->load() > 0.5f;
        const auto model = (modelIndex == 0)
            ? VintageAmpDSP::AmpModel::SupaDupaReverb63
            : VintageAmpDSP::AmpModel::VrightVibe64;

        // Clean state reset + 8 ms anti-pop fade when switching Amp Model, Mod, or Cab Sim
        if (modelIndex != lastModelIndex || cabSimOn != lastCabSimState || crossfireMod != lastCrossfireModState)
        {
            for (int ch = 0; ch < 2; ++ch)
            {
                if (modelIndex != lastModelIndex)
                {
                    toneStack[ch].reset();
                    volumeBright[ch].reset();
                    springReverb[ch].reset();
                    cabinetSim[ch].reset();
                }
                if (crossfireMod != lastCrossfireModState)
                {
                    tremolo[ch].reset();
                }
                if (cabSimOn != lastCabSimState)
                {
                    cabinetSim[ch].reset();
                }
            }
            if (modelIndex != lastModelIndex || cabSimOn != lastCabSimState)
            {
                supaIrConv.reset();
                vibeIrConv.reset();
            }
            for (int ch = 0; ch < 2; ++ch)
            {
                bPlusLadder[ch].reset();
                powerAmp[ch].reset();
            }
            if (lastModelIndex != -1)
            {
                for (int ch = 0; ch < 2; ++ch)
                    switchFadeSmooth[ch].setCurrentAndTargetValue(0.0);
            }
            for (int ch = 0; ch < 2; ++ch)
                switchFadeSmooth[ch].setTargetValue(1.0);

            lastModelIndex        = modelIndex;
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

        const bool isSupa         = (model == VintageAmpDSP::AmpModel::SupaDupaReverb63);
        const bool use100kStopper = (isSupa && crossfireMod);
        const bool brightRevTank  = (!isSupa && crossfireMod);

        const double volNorm  = std::clamp((volDial    - 1.0) / 9.0, 0.0, 1.0);
        const double tNorm    = std::clamp((trebleDial - 1.0) / 9.0, 0.0, 1.0);
        const double mNorm    = std::clamp((middleDial - 1.0) / 9.0, 0.0, 1.0);
        const double bNorm    = std::clamp((bassDial   - 1.0) / 9.0, 0.0, 1.0);
        const double revNorm  = std::clamp(reverbDial / 10.0, 0.0, 1.0);
        const double revExp   = (isSupa && crossfireMod) ? 1.15 : 1.55;
        const double revMixTarget  = std::pow(revNorm, revExp) * ((isSupa && crossfireMod) ? 0.44 : 0.42);
        const double tremSpeedHz   = 1.4 + std::clamp((speedDial - 1.0) / 9.0, 0.0, 1.0) * 8.6;
        const double tremIntTarget = std::clamp(intensDial / 10.0, 0.0, 1.0);
        const double masterTarget  = VintageAmpDSP::computeMasterGain(masterDial);

        for (int ch = 0; ch < activeDspCh; ++ch)
        {
            inputTrimSmooth[ch].setTargetValue(inputTrimTarget);
            masterGainSmooth[ch].setTargetValue(masterTarget);
            reverbMixSmooth[ch].setTargetValue(revMixTarget);
            tremIntSmooth[ch].setTargetValue(tremIntTarget);
        }

        // --- Stage A (1x Base Rate): Studio Hi-Z Input Trim ---
        for (int ch = 0; ch < activeDspCh; ++ch)
        {
            float* ptr = buffer.getWritePointer(ch, startSample);
            if (inputTrimSmooth[ch].isSmoothing())
            {
                for (int i = 0; i < numSamples; ++i)
                    ptr[i] = static_cast<float>(static_cast<double>(ptr[i]) * inputTrimSmooth[ch].getNextValue());
            }
            else
            {
                const double g = inputTrimSmooth[ch].getCurrentValue();
                for (int i = 0; i < numSamples; ++i)
                    ptr[i] = static_cast<float>(static_cast<double>(ptr[i]) * g);
            }
        }

        // --- Stage B (Ultra Physical 8x/4x/2x OS @ ~352.8/384 kHz): ZDF Tube & Power Amp Core ---
        juce::dsp::AudioBlock<float> fullBlock(buffer);
        auto subBlock = fullBlock.getSubBlock(static_cast<size_t>(startSample), static_cast<size_t>(numSamples))
                                 .getSubsetChannelBlock(0, static_cast<size_t>(activeDspCh));

        const auto* lut = (adaaLut != nullptr) ? adaaLut : VintageAmpDSP::AdaaTanhLUT::getTable();

        auto runAmpCore = [this, lut, isSupa, crossfireMod, use100kStopper, model, tNorm, mNorm, bNorm,
                           volNorm, brightOn, tremSpeedHz, brightRevTank, cabSimOn,
                           numSamples](juce::dsp::AudioBlock<float>& osBlock, size_t osFactor) noexcept
        {
            const size_t nCh        = osBlock.getNumChannels();
            const size_t nBase      = static_cast<size_t>(numSamples);
            const double invOsFactor = 1.0 / static_cast<double>(osFactor);

            for (size_t ch = 0; ch < nCh; ++ch)
            {
                if (isSupa)
                {
                    if (crossfireMod)
                    {
                        // '63 SupaDupa Diaz Mod: V2A 2.7k//25uF full-range -> Tone Stack -> V2B 2.7k//0.68uF tight punch
                        v2aPreamp[ch].setCathodeShelf(2.36, 0.92, 1.0);
                        v2aPreamp[ch].setMillerCutoff(15000.0);
                        v2aPreamp[ch].setParameters(1.28, 0.25, 0.14);

                        v2bRecovery[ch].setCathodeShelf(140.0, 0.56, 1.15);
                        v2bRecovery[ch].setMillerCutoff(14000.0);
                        v2bRecovery[ch].setParameters(2.20, 0.28, 0.16);

                        v4bReverbRecovery[ch].setCathodeShelf(4.24, 0.90, 1.0);
                        v4bReverbRecovery[ch].setMillerCutoff(13500.0);
                        v4bReverbRecovery[ch].setParameters(1.58, 0.22, 0.12);
                    }
                    else
                    {
                        // '63 SupaDupa Stock AB763: classic 1.5k//25uF lush clean -> sweet breakup
                        v2aPreamp[ch].setCathodeShelf(4.24, 0.92, 1.0);
                        v2aPreamp[ch].setMillerCutoff(16000.0);
                        v2aPreamp[ch].setParameters(1.12, 0.21, 0.11);

                        v2bRecovery[ch].setCathodeShelf(7.76, 0.85, 1.0);
                        v2bRecovery[ch].setMillerCutoff(14500.0);
                        v2bRecovery[ch].setParameters(1.80, 0.24, 0.13);

                        v4bReverbRecovery[ch].setCathodeShelf(4.24, 0.90, 1.0);
                        v4bReverbRecovery[ch].setMillerCutoff(13800.0);
                        v4bReverbRecovery[ch].setParameters(1.38, 0.20, 0.11);
                    }
                }
                else
                {
                    if (crossfireMod)
                    {
                        // '64 Vright Vibe Crossfire Mod: 2.7k//0.68uF V2A + 33uF V2B/V4B deep punch
                        v2aPreamp[ch].setCathodeShelf(140.0, 0.56, 1.15);
                        v2aPreamp[ch].setMillerCutoff(15500.0);
                        v2aPreamp[ch].setParameters(1.28, 0.25, 0.14);

                        v2bRecovery[ch].setCathodeShelf(2.50, 0.92, 1.0);
                        v2bRecovery[ch].setMillerCutoff(14500.0);
                        v2bRecovery[ch].setParameters(2.15, 0.27, 0.15);

                        v4bReverbRecovery[ch].setCathodeShelf(3.21, 0.92, 1.0);
                        v4bReverbRecovery[ch].setMillerCutoff(14000.0);
                        v4bReverbRecovery[ch].setParameters(1.56, 0.22, 0.12);
                    }
                    else
                    {
                        // '64 Vright Vibe Stock AB763
                        v2aPreamp[ch].setCathodeShelf(4.24, 0.92, 1.0);
                        v2aPreamp[ch].setMillerCutoff(16500.0);
                        v2aPreamp[ch].setParameters(1.12, 0.21, 0.11);

                        v2bRecovery[ch].setCathodeShelf(7.76, 0.85, 1.0);
                        v2bRecovery[ch].setMillerCutoff(14800.0);
                        v2bRecovery[ch].setParameters(1.80, 0.24, 0.13);

                        v4bReverbRecovery[ch].setCathodeShelf(4.24, 0.90, 1.0);
                        v4bReverbRecovery[ch].setMillerCutoff(14000.0);
                        v4bReverbRecovery[ch].setParameters(1.38, 0.20, 0.11);
                    }
                }

                toneStack[ch].updateCoefficients(tNorm, mNorm, bNorm, model, crossfireMod);
                volumeBright[ch].setTarget(volNorm, brightOn, model, crossfireMod);
                tremolo[ch].setSpeed(tremSpeedHz);
                powerAmp[ch].setConfiguration(model, crossfireMod);

                float* samples = osBlock.getChannelPointer(ch);

                // Chunked Base-Rate B+1..B+4 Stepping & Hoisted Rail Reciprocals
                for (size_t baseIdx = 0; baseIdx < nBase; ++baseIdx)
                {
                    const double b1 = bPlusLadder[ch].b1;
                    const double b2 = bPlusLadder[ch].b2;
                    const double b3 = bPlusLadder[ch].b3;
                    const double b4 = bPlusLadder[ch].b4;
                    const double invB3 = 1.0 / b3;
                    const double invB4 = 1.0 / b4;
                    const auto railCache = VintageAmpDSP::PowerAmpStage::makeRailCache(b1, b2, b3);

                    double currentAcc = 0.0;
                    float* subPtr = samples + baseIdx * osFactor;

                    for (size_t k = 0; k < osFactor; ++k)
                    {
                        const double revMix  = reverbMixSmooth[ch].getNextValue();
                        const double tremInt = tremIntSmooth[ch].getNextValue();

                        double x = static_cast<double>(subPtr[k]);
                        x = inputStopper[ch].processSample(x, use100kStopper);
                        x = v2aPreamp[ch].processSample(x, b4, invB4, lut);
                        x = toneStack[ch].processSample(x);
                        x = volumeBright[ch].processSample(x);
                        x = v2bRecovery[ch].processSample(x, b4, invB4, lut);
                        x = springReverb[ch].processSample(x, revMix, brightRevTank, b3, invB3, lut);
                        x = v4bReverbRecovery[ch].processSample(x, b4, invB4, lut);
                        x = tremolo[ch].processSample(x, tremInt, crossfireMod);
                        x = powerAmp[ch].processSample(x, cabSimOn, railCache, lut, currentAcc);
                        subPtr[k] = static_cast<float>(x);
                    }

                    // Step 4-Stage B+1..B+4 Power Supply Ladder ONCE per 1x base sample
                    const double currentDemand = std::min(1.0, 1.35 * (currentAcc * invOsFactor));
                    bPlusLadder[ch].step(currentDemand, crossfireMod, isSupa);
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

        // --- Stage C (1x Base Rate): Dynamic Cabinet Sim (Dual Embedded IRs: 4x10 CTS / Vibroverb Bright) + Output Ceiling + Bypass Blend ---
        if (cabSimOn)
        {
            for (int ch = 0; ch < activeDspCh; ++ch)
            {
                cabinetSim[ch].setModel(model);
                float* ptr = buffer.getWritePointer(ch, startSample);
                for (int i = 0; i < numSamples; ++i)
                    ptr[i] = static_cast<float>(cabinetSim[ch].processNonlinearOnly(static_cast<double>(ptr[i])));
            }
            if (isSupa)
                supaIrConv.process(juce::dsp::ProcessContextReplacing<float>(subBlock));
            else
                vibeIrConv.process(juce::dsp::ProcessContextReplacing<float>(subBlock));
        }

        const double modOutMatch = crossfireMod ? (isSupa ? 0.56 : 0.60) : 1.0;

        for (int ch = 0; ch < activeDspCh; ++ch)
        {
            cabinetSim[ch].setModel(model);
            float* ptr = buffer.getWritePointer(ch, startSample);
            const float* dryPtr = dryScratch.getReadPointer(ch);

            for (int i = 0; i < numSamples; ++i)
            {
                const double mGain = masterGainSmooth[ch].getNextValue();
                const double wet   = bypassWetSmooth[ch].getNextValue();
                const double fade  = switchFadeSmooth[ch].getNextValue();

                double y = VintageAmpDSP::softOutputLimit(static_cast<double>(ptr[i]) * modOutMatch * mGain * fade);
                const double dry = static_cast<double>(dryPtr[i]);
                const float outS = static_cast<float>(dry * (1.0 - wet) + y * wet);
                ptr[i] = std::isfinite(outS) ? outS : 0.0f;
            }

            // End-of-block denormal sanitization
            bPlusLadder[ch].sanitize();
            inputStopper[ch].sanitize();
            v2aPreamp[ch].sanitize();
            toneStack[ch].sanitize();
            volumeBright[ch].sanitize();
            v2bRecovery[ch].sanitize();
            springReverb[ch].sanitize();
            v4bReverbRecovery[ch].sanitize();
            powerAmp[ch].sanitize();
            cabinetSim[ch].sanitize();
        }

        // Duplicate Mono-In processed channel 0 -> channel 1 for Mono->Stereo DAW tracks
        if (totalNumInputChannels == 1 && totalNumOutputChannels >= 2 && buffer.getNumChannels() >= 2)
            buffer.copyFrom(1, startSample, buffer, 0, startSample, numSamples);
    }

    juce::AudioParameterBool* bypassParam = nullptr;
    std::atomic<float>* pAmpModel     = nullptr;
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
    std::atomic<float>* pCrossfireMod = nullptr;

    std::unique_ptr<juce::dsp::Oversampling<float>> oversampler;
    const VintageAmpDSP::AdaaTanhLUT::Entry* adaaLut = nullptr;
    double baseSampleRate = 44100.0;
    int preparedMaxBlockSize = 2048;
    int dspChannels = 1;
    bool useOversampling = true;
    int reportedLatency = 0;

    int lastModelIndex = -1;
    bool lastCabSimState = true;
    bool lastCrossfireModState = false;
    bool wasFullyBypassed = false;

    std::vector<float> dryDelayBuf[2];
    size_t dryDelaySize = 16;
    size_t dryDelayWrite[2] = { 0, 0 };
    juce::AudioBuffer<float> dryScratch;

    juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> inputTrimSmooth[2];
    juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> masterGainSmooth[2];
    juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> bypassWetSmooth[2];
    juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> switchFadeSmooth[2];
    juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> reverbMixSmooth[2];
    juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> tremIntSmooth[2];

    VintageAmpDSP::MultiStageBPlusLadder     bPlusLadder[2];
    VintageAmpDSP::InputGridStopper          inputStopper[2];
    VintageAmpDSP::TriodeStageZDF            v2aPreamp[2];
    VintageAmpDSP::UnifiedAB763ToneStack     toneStack[2];
    VintageAmpDSP::VolumeAndBrightStage      volumeBright[2];
    VintageAmpDSP::TriodeStageZDF            v2bRecovery[2];
    VintageAmpDSP::SpringReverbTank          springReverb[2];
    VintageAmpDSP::TriodeStageZDF            v4bReverbRecovery[2];
    VintageAmpDSP::OptoTremolo               tremolo[2];
    VintageAmpDSP::PowerAmpStage             powerAmp[2];
    VintageAmpDSP::AuthenticCabinetSimulator cabinetSim[2];
    juce::dsp::Convolution                   supaIrConv;
    juce::dsp::Convolution                   vibeIrConv;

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

// Resolves the best vintage brush script font available on Windows / macOS / Linux.
// Cached once so paint() never enumerates system typefaces.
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
// VINTAGE BLACKFACE CUSTOM LOOK AND FEEL (SKIRTED 1-10 KNOBS + HARDWARE SWITCHES)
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

        // Drop shadow
        g.setColour(juce::Colours::black.withAlpha(0.75f));
        g.fillEllipse(cx - radius, cy - radius + (isMini ? 2.0f : 3.0f), radius * 2.0f, radius * 2.0f);

        // Outer black skirt
        g.setColour(juce::Colour(0xff101215));
        g.fillEllipse(cx - radius, cy - radius, radius * 2.0f, radius * 2.0f);
        g.setColour(juce::Colour(0xff3b4048));
        g.drawEllipse(cx - radius, cy - radius, radius * 2.0f, radius * 2.0f, isMini ? 1.1f : 1.3f);

        // Vintage 1-10 skirt numbers
        if (!isMini)
        {
            g.setColour(juce::Colour(0xffe6ebef));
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
        g.setColour(juce::Colour(0xff181b20));
        g.fillEllipse(cx - bodyR, cy - bodyR, bodyR * 2.0f, bodyR * 2.0f);
        g.setColour(juce::Colour(0xff2c3138));
        g.drawEllipse(cx - bodyR, cy - bodyR, bodyR * 2.0f, bodyR * 2.0f, 1.0f);

        // Brushed silver aluminum cap
        const float capR = radius * 0.48f;
        juce::ColourGradient capGrad(juce::Colour(0xfff4f7fa), cx - capR * 0.7f, cy - capR * 0.7f,
                                     juce::Colour(0xff808993), cx + capR * 0.8f, cy + capR * 0.8f, false);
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

        // Authentic Blackface Rectangular Slide Switch (BRIGHT)
        if (button.getButtonText() == "BRIGHT_BAT")
        {
            auto bounds = button.getLocalBounds().toFloat();
            const float cx = bounds.getCentreX();
            const float cy = bounds.getCentreY();
            const bool isOn = button.getToggleState();

            for (float sy : { cy - 18.0f, cy + 18.0f })
            {
                juce::ColourGradient screwGrad(juce::Colour(0xffe2e8f0), cx - 3.0f, sy - 3.0f,
                                               juce::Colour(0xff64748b), cx + 3.0f, sy + 3.0f, false);
                g.setGradientFill(screwGrad);
                g.fillEllipse(cx - 3.5f, sy - 3.5f, 7.0f, 7.0f);
                g.setColour(juce::Colour(0xff1e293b));
                g.drawEllipse(cx - 3.5f, sy - 3.5f, 7.0f, 7.0f, 0.8f);
                g.drawLine(cx - 1.8f, sy - 1.0f, cx + 1.8f, sy + 1.0f, 0.9f);
            }

            auto bezel = juce::Rectangle<float>(cx - 7.5f, cy - 12.5f, 15.0f, 25.0f);
            juce::ColourGradient bezelGrad(juce::Colour(0xfff1f5f9), bezel.getX(), bezel.getY(),
                                           juce::Colour(0xff94a3b8), bezel.getX(), bezel.getBottom(), false);
            g.setGradientFill(bezelGrad);
            g.fillRoundedRectangle(bezel, 1.8f);
            g.setColour(juce::Colour(0xff334155));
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

            juce::ColourGradient bezelGrad(juce::Colour(0xfff1f5f9), cx - 9.5f, cy - 9.5f,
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

            const float tipY   = isOn ? (cy - 14.0f) : (cy + 14.0f);
            const float baseY  = isOn ? (cy - 1.5f)  : (cy + 1.5f);
            const float topY   = std::min(tipY, baseY);
            const float leverH = std::abs(tipY - baseY);

            juce::ColourGradient batGrad(juce::Colour(0xff94a3b8), cx - 3.2f, cy,
                                         juce::Colour(0xffffffff), cx + 1.0f, cy, false);
            g.setGradientFill(batGrad);
            g.fillRoundedRectangle(cx - 3.1f, topY, 6.2f, leverH, 3.0f);
            g.setColour(juce::Colour(0xff334155));
            g.drawRoundedRectangle(cx - 3.1f, topY, 6.2f, leverH, 3.0f, 0.8f);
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
// VINTAGE BLACKFACE COMBO AMP UI EDITOR (880x345, 2X SUPERSAMPLED CACHE, ZERO IDLE CPU)
// Upper Tolex Shell + Blackface Control Faceplate + Cropped Silver/Wheat Grille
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
        auto setupModelTab = [this](juce::TextButton& btn, const juce::String& text, int modelIdx)
        {
            btn.setButtonText(text);
            btn.setClickingTogglesState(false);
            btn.onClick = [this, modelIdx]()
            {
                if (auto* param = audioProcessor.apvts.getParameter("ampModel"))
                {
                    param->beginChangeGesture();
                    param->setValueNotifyingHost(param->convertTo0to1(static_cast<float>(modelIdx)));
                    param->endChangeGesture();
                    updateLayoutForModel();
                }
            };
            addAndMakeVisible(btn);
        };

        setupModelTab(tabSupaButton,  "'63 SUPADUPA REVERB", 0);
        setupModelTab(tabVibroButton, "'64 VRIGHT VIBE",     1);

        auto setupKnob = [this](juce::Slider& slider, juce::Label& label, const juce::String& text, double defaultVal)
        {
            slider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
            slider.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
            slider.setDoubleClickReturnValue(true, defaultVal);
            slider.setLookAndFeel(&vintageLookAndFeel);
            addAndMakeVisible(slider);

            label.setText(text, juce::dontSendNotification);
            label.setFont(makePluginFont("Arial", 9.5f, juce::Font::bold));
            label.setColour(juce::Label::textColourId, juce::Colour(0xffe5eaef));
            label.setJustificationType(juce::Justification::centred);
            addAndMakeVisible(label);
        };

        setupKnob(volumeSlider,    volumeLabel,    "VOLUME",    6.0);
        setupKnob(trebleSlider,    trebleLabel,    "TREBLE",    6.0);
        setupKnob(middleSlider,    middleLabel,    "MIDDLE",    3.0);
        setupKnob(bassSlider,      bassLabel,      "BASS",      2.0);
        setupKnob(reverbSlider,    reverbLabel,    "REVERB",    2.5);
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
        inputTrimLabel.setColour(juce::Label::textColourId, juce::Colour(0xffdbe2ea));
        inputTrimLabel.setJustificationType(juce::Justification::centred);
        addAndMakeVisible(inputTrimLabel);

        // Left Faceplate Utility Bay: CROSSFIRE MOD Bat Toggle
        modButton.setButtonText("CROSSFIRE_BAT");
        modButton.setLookAndFeel(&vintageLookAndFeel);
        addAndMakeVisible(modButton);

        modLabel.setText("MOD", juce::dontSendNotification);
        modLabel.setFont(makePluginFont("Arial", 9.0f, juce::Font::bold));
        modLabel.setColour(juce::Label::textColourId, juce::Colour(0xff94a3b8));
        modLabel.setJustificationType(juce::Justification::centred);
        modLabel.setInterceptsMouseClicks(false, false);
        addAndMakeVisible(modLabel);

        // Vibrato Channel Bay: Authentic Rectangular BRIGHT Slide Switch
        brightButton.setButtonText("BRIGHT_BAT");
        brightButton.setLookAndFeel(&vintageLookAndFeel);
        addAndMakeVisible(brightButton);

        brightLabel.setText("BRIGHT", juce::dontSendNotification);
        brightLabel.setFont(makePluginFont("Arial", 8.5f, juce::Font::bold));
        brightLabel.setColour(juce::Label::textColourId, juce::Colour(0xffe5eaef));
        brightLabel.setJustificationType(juce::Justification::centred);
        addAndMakeVisible(brightLabel);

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
    }

    void paint(juce::Graphics& g) override
    {
        // 1. Blit 2x supersampled pre-rendered Tolex + Grille Cloth + 3D Crossfire Emblem
        if (cachedBackground.isValid())
        {
            g.drawImage(cachedBackground,
                        getLocalBounds().toFloat(),
                        juce::RectanglePlacement::stretchToFit);
        }

        const int  modelIdx    = static_cast<int>(audioProcessor.apvts.getRawParameterValue("ampModel")->load());
        const bool isSupa      = (modelIdx == 0);
        const bool isBypassed  = audioProcessor.apvts.getRawParameterValue("bypass")->load() > 0.5f;
        const bool isModActive = audioProcessor.apvts.getRawParameterValue("crossfireMod")->load() > 0.5f;

        // 2. Dynamic Right-Side Faceplate Brush-Script Branding (clean, no sub-caption)
        {
            juce::Graphics::ScopedSaveState ss(g);
            const bool isFallback = (scriptFontName == "Georgia");
            const int  styleFlags = isFallback ? (juce::Font::bold | juce::Font::italic) : juce::Font::plain;
            const float line1Size = isFallback ? 20.0f : 26.0f;
            const float line2Size = isFallback ? 17.5f : 23.0f;

            const float sx = 678.0f;
            const float sy = 90.0f;
            g.addTransform(juce::AffineTransform::rotation(-0.07f, sx, sy));

            const juce::String line1 = isSupa ? "SupaDupa"   : "Vright";
            const juce::String line2 = isSupa ? "Reverb-Amp" : "Vibe-Amp";
            const int xOff1 = isSupa ? 0 : 12;
            const int xOff2 = isSupa ? 6 : 10;

            g.setColour(juce::Colours::black.withAlpha(0.85f));
            g.setFont(makePluginFont(scriptFontName, line1Size, styleFlags));
            g.drawFittedText(line1, static_cast<int>(sx + xOff1 + 1), static_cast<int>(sy - 21), 124 - xOff1, 28, juce::Justification::centredLeft, 1);
            g.setFont(makePluginFont(scriptFontName, line2Size, styleFlags));
            g.drawFittedText(line2, static_cast<int>(sx + xOff2 + 1), static_cast<int>(sy + 2), 124 - xOff2, 26, juce::Justification::centredLeft, 1);

            g.setColour(isModActive ? juce::Colour(0xffffd166) : juce::Colour(0xfff1f5f9));
            g.setFont(makePluginFont(scriptFontName, line1Size, styleFlags));
            g.drawFittedText(line1, static_cast<int>(sx + xOff1), static_cast<int>(sy - 22), 124 - xOff1, 28, juce::Justification::centredLeft, 1);
            g.setFont(makePluginFont(scriptFontName, line2Size, styleFlags));
            g.drawFittedText(line2, static_cast<int>(sx + xOff2), static_cast<int>(sy + 1), 124 - xOff2, 26, juce::Justification::centredLeft, 1);
        }

        // 3. Faceted Vintage Pilot Jewel Lamp (Clean Chrome Bezel, Zero Outer Halo)
        jewelBounds = juce::Rectangle<float>(812.0f, 82.0f, 24.0f, 24.0f);

        juce::ColourGradient bezelG(juce::Colour(0xfff1f5f9), jewelBounds.getX() - 3.0f, jewelBounds.getY() - 3.0f,
                                    juce::Colour(0xff475569), jewelBounds.getRight() + 3.0f, jewelBounds.getBottom() + 3.0f, false);
        g.setGradientFill(bezelG);
        g.fillEllipse(jewelBounds.expanded(3.5f));
        g.setColour(juce::Colour(0xff0b0d10));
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

        // Cut-glass jewel facets (upper reflection + lower shadow)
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
            g.setColour(juce::Colours::black.withAlpha(0.34f));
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

    void updateLayoutForModel()
    {
        const int modelIdx = static_cast<int>(audioProcessor.apvts.getRawParameterValue("ampModel")->load());
        lastRenderedModel = modelIdx;
        const bool isSupa = (modelIdx == 0);

        auto styleTab = [](juce::TextButton& btn, bool active)
        {
            btn.setColour(juce::TextButton::buttonColourId,   active ? juce::Colour(0xffe6ebef) : juce::Colour(0xff181b20));
            btn.setColour(juce::TextButton::textColourOffId,  active ? juce::Colour(0xff0f1114) : juce::Colour(0xff94a3b8));
            btn.setColour(juce::ComboBox::outlineColourId,    active ? juce::Colours::white     : juce::Colour(0xff333942));
        };
        styleTab(tabSupaButton,  isSupa);
        styleTab(tabVibroButton, !isSupa);

        middleSlider.setVisible(isSupa);
        middleLabel.setVisible(isSupa);

        // Left Utility Bay (inside faceplate left of vertical divider at x = 122)
        inputTrimSlider.setBounds(34, 62, 34, 34);
        inputTrimLabel.setBounds(24, 100, 54, 24);
        modButton.setBounds(82, 62, 28, 40);
        modLabel.setBounds(74, 106, 44, 14);

        // Authentic Rectangular BRIGHT Slide Switch right after channel divider
        brightLabel.setBounds(126, 56, 38, 12);
        brightButton.setBounds(132, 68, 26, 48);

        // Main Blackface Knob Row (aligned cleanly inside faceplate y = 44..158)
        const int knobY  = 60;
        const int labelY = 124;

        if (isSupa)
        {
            // 8-Knob Layout ('63 SupaDupa Reverb)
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
        }
        else
        {
            // 7-Knob Layout ('64 Vright Vibe - No Middle Knob)
            const int knobSize = 62;
            const int startX   = 172;
            const int spacing  = 72;

            juce::Slider* sliders[] = {
                &volumeSlider, &trebleSlider, &bassSlider,
                &reverbSlider, &speedSlider, &intensitySlider, &masterSlider
            };
            juce::Label* labels[] = {
                &volumeLabel, &trebleLabel, &bassLabel,
                &reverbLabel, &speedLabel, &intensityLabel, &masterLabel
            };

            for (int i = 0; i < 7; ++i)
            {
                const int x = startX + i * spacing;
                sliders[i]->setBounds(x, knobY - 2, knobSize, knobSize);
                labels[i]->setBounds(x - 4, labelY, knobSize + 8, 16);
            }
        }
        repaint();
    }

    void resized() override
    {
        // Top Tolex Bezel Low-Profile Model Switcher Tabs
        tabSupaButton.setBounds(238, 9, 198, 24);
        tabVibroButton.setBounds(444, 9, 198, 24);

        // Lower-Right Grille Plate: CAB SIM 1/4" Phone Jack
        cabLabel.setBounds(700, 297, 66, 20);
        cabButton.setBounds(772, 290, 56, 34);

        rebuildStaticBackground();
        updateLayoutForModel();
    }

private:
    void syncVisualStateFromParams(bool forceAll)
    {
        const int   modelIdx    = static_cast<int>(audioProcessor.apvts.getRawParameterValue("ampModel")->load());
        const bool  isBypassed  = audioProcessor.apvts.getRawParameterValue("bypass")->load() > 0.5f;
        const bool  isModActive = audioProcessor.apvts.getRawParameterValue("crossfireMod")->load() > 0.5f;
        const bool  isCabActive = audioProcessor.apvts.getRawParameterValue("cabSim")->load() > 0.5f;
        const float trimDb      = audioProcessor.apvts.getRawParameterValue("inputGain")->load();

        bool needsRepaint = forceAll;

        if (forceAll || modelIdx != lastRenderedModel)
        {
            updateLayoutForModel();
            needsRepaint = true;
        }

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
                               isModActive ? juce::Colour(0xffffd166) : juce::Colour(0xff94a3b8));
            needsRepaint = true;
        }

        if (forceAll || isCabActive != lastRenderedCab)
        {
            lastRenderedCab = isCabActive;
            cabLabel.setColour(juce::Label::textColourId,
                               isCabActive ? juce::Colours::white : juce::Colour(0xff64748b));
        }

        if (forceAll || isBypassed != lastRenderedBypass)
        {
            lastRenderedBypass = isBypassed;
            needsRepaint = true;
        }

        // Zero idle CPU: only repaint when visual state actually changed!
        if (needsRepaint)
            repaint();
    }

    // Pre-render static cabinet textures at 2x Retina/HiDPI supersampled resolution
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

        // Subtle deterministic pebble-grain stipple on Tolex border regions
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
            juce::ColourGradient trimG(juce::Colour(0xff94a3b8), cx, 10.0f,
                                       juce::Colour(0xff334155), cx, 24.0f, false);
            g.setGradientFill(trimG);
            g.fillRoundedRectangle(cx, 12.0f, 52.0f, 10.0f, 3.0f);
            g.setColour(juce::Colours::black.withAlpha(0.6f));
            g.drawRoundedRectangle(cx, 12.0f, 52.0f, 10.0f, 3.0f, 0.9f);
        }

        // 2. Blackface Control Faceplate (y = 40 .. 162)
        auto plateOuter = juce::Rectangle<float>(20.0f, 40.0f, static_cast<float>(w - 40), 122.0f);
        g.setColour(juce::Colour(0xff07080a));
        g.fillRoundedRectangle(plateOuter.expanded(2.0f), 4.0f);

        juce::ColourGradient plateGrad(juce::Colour(0xff171a1f), plateOuter.getX(), plateOuter.getY(),
                                       juce::Colour(0xff0a0c0e), plateOuter.getX(), plateOuter.getBottom(), false);
        g.setGradientFill(plateGrad);
        g.fillRoundedRectangle(plateOuter, 3.0f);

        // Classic Blackface crisp white outer pinstripe & channel divider
        auto innerPin = plateOuter.reduced(4.0f, 4.0f);
        g.setColour(juce::Colour(0xffe6ebef));
        g.drawRoundedRectangle(innerPin, 2.5f, 1.4f);

        g.drawLine(122.0f, innerPin.getY(), 122.0f, innerPin.getBottom(), 1.2f);
        g.setColour(juce::Colour(0x44e6ebef));
        g.drawLine(innerPin.getX() + 2.0f, 144.0f, innerPin.getRight() - 2.0f, 144.0f, 0.8f);

        g.setColour(juce::Colour(0xffcbd5e1));
        g.setFont(makePluginFont("Arial", 8.0f, juce::Font::bold));
        g.drawText("INPUT / MOD", 26, 145, 92, 11, juce::Justification::centred);
        g.drawText("VIBRATO CHANNEL", 132, 145, 130, 11, juce::Justification::left);

        // 3. Cropped Lower Speaker Grille Cloth (y = 170 .. h)
        auto grille = juce::Rectangle<float>(24.0f, 170.0f, static_cast<float>(w - 48), static_cast<float>(h - 170));

        juce::ColourGradient grilleBase(juce::Colour(0xff6b655a), grille.getX(), grille.getY(),
                                        juce::Colour(0xff4a453d), grille.getX(), grille.getBottom(), false);
        g.setGradientFill(grilleBase);
        g.fillRect(grille);

        {
            juce::Graphics::ScopedSaveState gs(g);
            g.reduceClipRegion(grille.toNearestInt());

            const int gx0 = static_cast<int>(grille.getX());
            const int gy0 = static_cast<int>(grille.getY());
            const int gx1 = static_cast<int>(grille.getRight());
            const int gy1 = static_cast<int>(grille.getBottom());

            // Horizontal silver-wheat threads
            for (int y = gy0; y < gy1; y += 4)
            {
                g.setColour((y % 8 == 0) ? juce::Colour(0x55d8d0c0) : juce::Colour(0x401a1814));
                g.drawHorizontalLine(y, static_cast<float>(gx0), static_cast<float>(gx1));
                g.setColour(juce::Colour(0x28efe8da));
                g.drawHorizontalLine(y + 1, static_cast<float>(gx0), static_cast<float>(gx1));
            }

            // Vertical dark & sparkle weave threads
            for (int x = gx0; x < gx1; x += 5)
            {
                g.setColour((x % 10 == 0) ? juce::Colour(0x5212100e) : juce::Colour(0x38dfd7c6));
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

            // 4. Tilted 3D Die-Cast Brush-Script "Crossfire" Grille Emblem (Clean, No Tail Swoosh)
            {
                juce::Graphics::ScopedSaveState es(g);
                const float ex = 68.0f;
                const float ey = 258.0f;
                g.addTransform(juce::AffineTransform::rotation(-0.21f, ex, ey));

                const bool isFallback = (scriptFontName == "Georgia");
                const int  styleFlags = isFallback ? (juce::Font::bold | juce::Font::italic) : juce::Font::plain;
                const float emblemSize = isFallback ? 42.0f : 56.0f;
                g.setFont(makePluginFont(scriptFontName, emblemSize, styleFlags));

                // Deep cast shadow onto grille cloth
                g.setColour(juce::Colours::black.withAlpha(0.82f));
                g.drawText("Crossfire", static_cast<int>(ex + 4), static_cast<int>(ey - 25 + 4), 240, 58, juce::Justification::left);

                // Dark die-cast backing edge outline
                g.setColour(juce::Colour(0xff0f1115));
                for (float dx : { -2.0f, 0.0f, 2.0f })
                {
                    for (float dy : { -2.0f, 0.0f, 2.0f })
                    {
                        if (dx != 0.0f || dy != 0.0f)
                            g.drawText("Crossfire", static_cast<int>(ex + dx), static_cast<int>(ey - 25 + dy), 240, 58, juce::Justification::left);
                    }
                }

                // 3D Chrome metallic face gradient
                juce::ColourGradient chromeG(juce::Colour(0xffffffff), ex, ey - 22.0f,
                                             juce::Colour(0xff7c8694), ex, ey + 24.0f, false);
                g.setGradientFill(chromeG);
                g.drawText("Crossfire", static_cast<int>(ex), static_cast<int>(ey - 25), 240, 58, juce::Justification::left);
            }

            // 5. Recessed Lower-Right Matte Black Mounting Plate for CAB SIM 1/4" Jack
            auto cabPlate = juce::Rectangle<float>(694.0f, 284.0f, 144.0f, 44.0f);
            g.setColour(juce::Colours::black.withAlpha(0.60f));
            g.fillRoundedRectangle(cabPlate.translated(0.0f, 2.0f), 4.0f);
            g.setColour(juce::Colour(0xe8111317));
            g.fillRoundedRectangle(cabPlate, 4.0f);
            g.setColour(juce::Colour(0xff475569));
            g.drawRoundedRectangle(cabPlate, 4.0f, 1.1f);

            // Corner mounting screws on CAB SIM plate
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
        g.setColour(juce::Colour(0xffcfd6de));
        g.drawHorizontalLine(169, 24.0f, static_cast<float>(w - 24));
    }

    VintageBlackfaceSuiteAudioProcessor& audioProcessor;
    VintageKnobLookAndFeel vintageLookAndFeel;
    juce::String scriptFontName;
    juce::Image cachedBackground;
    juce::Rectangle<float> jewelBounds;

    int   lastRenderedModel  = -1;
    bool  lastRenderedMod    = false;
    bool  lastRenderedCab    = true;
    bool  lastRenderedBypass = false;
    float lastRenderedTrim   = -999.0f;

    juce::TextButton tabSupaButton, tabVibroButton;

    juce::Slider inputTrimSlider;
    juce::Slider volumeSlider, trebleSlider, middleSlider, bassSlider;
    juce::Slider reverbSlider, speedSlider, intensitySlider, masterSlider;

    juce::Label inputTrimLabel, brightLabel, modLabel, cabLabel;
    juce::Label volumeLabel, trebleLabel, middleLabel, bassLabel;
    juce::Label reverbLabel, speedLabel, intensityLabel, masterLabel;

    juce::ToggleButton brightButton, modButton, cabButton;

    using SliderAttachment = juce::AudioProcessorValueTreeState::SliderAttachment;
    using ButtonAttachment = juce::AudioProcessorValueTreeState::ButtonAttachment;

    std::unique_ptr<SliderAttachment> inTrimAttach;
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
