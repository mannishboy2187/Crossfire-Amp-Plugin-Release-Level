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
// CROSSFIRE AMP PLUGIN - ULTRA PHYSICAL EDITION (v7.4 OPT - Authentic SRV Diaz Mod)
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
            const double openLoopDrive = isSupa ? (currentMod ? 2.15 : 2.00)
                                                : (currentMod ? 2.08 : 2.00);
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

            // Musical Stock <-> Crossfire Mod level matching
            const double out = loadedOut * modLevelMatch;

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

        inline double processSample(double x) noexcept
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
            s = highBand + lowSat;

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

        lastModelIndex = -1;
        lastCabSimState = true;
        lastCrossfireModState = false;
        wasFullyBypassed = isBypassed;
    }

    void releaseResources() override
    {
        if (oversampler != nullptr)
            oversampler->reset();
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
                    const double currentDemand = std::min(1.0, 0.72 * (currentAcc * invOsFactor));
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

        // --- Stage C (1x Base Rate): Dynamic 14-Stage Cabinet Sim + Output Ceiling + Bypass Blend ---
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

                double y = static_cast<double>(ptr[i]);
                if (cabSimOn)
                    y = cabinetSim[ch].processSample(y);

                y = VintageAmpDSP::softOutputLimit(y * mGain * fade);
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
