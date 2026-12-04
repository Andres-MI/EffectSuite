// Pruebas de medida del motor de audio. Se ejecutan sin tarjeta de sonido:
// comprueban con números lo que no se puede comprobar de oído en un servidor.
//
//   EffectSuiteMeasure                 ejecuta las pruebas (código de salida != 0 si alguna falla)
//   EffectSuiteMeasure --render <dir>  además escribe WAV de demostración en <dir>

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_dsp/juce_dsp.h>
#include <chrono>
#include <complex>
#include <cstdio>
#include <random>
#include <vector>

#include "dsp/GuitarChain.h"
#include "dsp/PitchTracker.h"

namespace
{
constexpr double pi = 3.14159265358979323846;
int failures = 0;

void check (bool ok, const char* what)
{
    std::printf ("   [%s] %s\n", ok ? " OK " : "FALLO", what);
    if (! ok) ++failures;
}

double dB (double v) { return 20.0 * std::log10 (std::max (v, 1e-12)); }

/** Pasa una señal por la cadena en bloques de tamaño blockSize. Deja en x el canal izquierdo
    y, si se pide, devuelve el derecho en rightOut. */
void runChain (fx::GuitarChain& chain, std::vector<float>& x, const fx::ChainParams& p, int blockSize = 64,
               std::vector<float>* rightOut = nullptr)
{
    std::vector<float> left ((size_t) blockSize), right ((size_t) blockSize);
    if (rightOut != nullptr) rightOut->assign (x.size(), 0.0f);

    for (size_t pos = 0; pos < x.size(); pos += (size_t) blockSize)
    {
        const size_t n = std::min ((size_t) blockSize, x.size() - pos);
        chain.process (x.data() + pos, left.data(), right.data(), (int) n, p);
        std::copy (left.begin(), left.begin() + (long) n, x.begin() + (long) pos);
        if (rightOut != nullptr) std::copy (right.begin(), right.begin() + (long) n, rightOut->begin() + (long) pos);
    }
}

std::vector<float> sine (double hz, double fs, double amp, size_t n)
{
    std::vector<float> x (n);
    for (size_t i = 0; i < n; ++i) x[i] = (float) (amp * std::sin (2.0 * pi * hz * (double) i / fs));
    return x;
}

/** Espectro de potencia de N = 2^order muestras (ventana rectangular: usar tonos en bins exactos). */
std::vector<double> powerSpectrum (const float* x, int order)
{
    const int n = 1 << order;
    juce::dsp::FFT fft (order);
    std::vector<float> buf ((size_t) (2 * n), 0.0f);
    std::copy (x, x + n, buf.begin());
    fft.performFrequencyOnlyForwardTransform (buf.data());
    std::vector<double> p ((size_t) (n / 2));
    for (int i = 0; i < n / 2; ++i) p[(size_t) i] = (double) buf[(size_t) i] * buf[(size_t) i];
    return p;
}

std::vector<float> syntheticRiff (double fs, double transpose);
std::vector<float> syntheticRiffForLevels (double fs, double transpose) { return syntheticRiff (fs, transpose); }

fx::ChainParams cleanParams()
{
    fx::ChainParams p;
    p.gateOn = false; p.odOn = false; p.ampOn = false; p.cabOn = false;
    return p;
}

//==============================================================================
/** Respuesta del control de tonos resolviendo el circuito por análisis nodal, sin usar la
    fórmula del modelo: es la referencia independiente contra la que se comprueba.

    Nudos: A (tras C1), O (salida, cursor del potenciómetro de agudos), B (unión agudos/graves),
    C (tras R4), D (unión graves/medios), W (cursor de medios, donde llega C3). */
std::complex<double> toneStackCircuit (const fx::ToneStackValues& v, double bass, double mid, double treble, double hz)
{
    using cd = std::complex<double>;
    const cd s (0.0, 2.0 * pi * hz);
    const double l = std::exp ((bass - 1.0) * 3.4);
    const double m = std::min (0.9999, std::max (0.0001, mid)), t = std::min (0.9999, std::max (0.0001, treble));

    struct Element { int a, b; cd y; };     // admitancia entre los nudos a y b; 0 = entrada, -1 = masa
    const Element elements[] {
        { 0, 1, s * v.C1 }, { 1, 2, 1.0 / ((1.0 - t) * v.R1) }, { 2, 3, 1.0 / (t * v.R1) },
        { 0, 4, 1.0 / v.R4 }, { 4, 3, s * v.C2 }, { 3, 5, 1.0 / (l * v.R2) },
        { 5, 6, 1.0 / ((1.0 - m) * v.R3) }, { 6, -1, 1.0 / (m * v.R3) }, { 4, 6, s * v.C3 } };

    cd Y[7][7] {};
    for (auto& e : elements)
    {
        Y[e.a][e.a] += e.y;
        if (e.b >= 0) { Y[e.b][e.b] += e.y; Y[e.a][e.b] -= e.y; Y[e.b][e.a] -= e.y; }
    }

    // Sistema 6x6 con la entrada fijada a 1 V; eliminación de Gauss con pivote
    cd A[6][7];
    for (int r = 0; r < 6; ++r) { for (int c = 0; c < 6; ++c) A[r][c] = Y[r + 1][c + 1]; A[r][6] = -Y[r + 1][0]; }

    for (int col = 0; col < 6; ++col)
    {
        int best = col;
        for (int r = col + 1; r < 6; ++r) if (std::abs (A[r][col]) > std::abs (A[best][col])) best = r;
        for (int c = 0; c < 7; ++c) std::swap (A[col][c], A[best][c]);
        for (int r = 0; r < 6; ++r)
        {
            if (r == col) continue;
            const cd k = A[r][col] / A[col][col];
            for (int c = col; c < 7; ++c) A[r][c] -= k * A[col][c];
        }
    }

    return A[1][6] / A[1][1];       // nudo O
}

//==============================================================================
void testToneStack()
{
    std::printf ("\n1. Control de tonos: modelo digital frente al circuito analógico\n");
    const fx::ToneStackValues* stacks[] { &fx::tonestacks::american, &fx::tonestacks::british, &fx::tonestacks::modern,
                                         &fx::tonestacks::tweed, &fx::tonestacks::chime, &fx::tonestacks::bass };
    const char* names[] { "american", "british", "modern", "tweed", "chime", "bass" };
    double worst = 0.0, maxGain = 0.0;

    for (int s = 0; s < 6; ++s)
    {
        fx::ToneStack ts;
        ts.setValues (*stacks[s]);
        ts.prepare (192000.0);

        for (double b : { 0.0, 0.5, 1.0 })
            for (double m : { 0.0, 0.5, 1.0 })
                for (double t : { 0.0, 0.5, 1.0 })
                {
                    ts.setControls (b, m, t);

                    for (double f = 40.0; f < 10000.0; f *= 1.1)
                    {
                        const double a = std::abs (toneStackCircuit (*stacks[s], b, m, t, f)), d = std::abs (ts.digitalResponse (f));
                        maxGain = std::max (maxGain, a);
                        if (a > 1e-4) worst = std::max (worst, std::abs (dB (a) - dB (d)));
                    }
                }

        ts.setControls (0.5, 0.5, 0.5);
        std::printf ("   %-9s todo a la mitad: 100 Hz %6.1f dB | 500 Hz %6.1f dB | 3 kHz %6.1f dB\n", names[s],
                     dB (std::abs (ts.digitalResponse (100.0))), dB (std::abs (ts.digitalResponse (500.0))),
                     dB (std::abs (ts.digitalResponse (3000.0))));
    }

    std::printf ("   error máximo entre el filtro digital y el circuito: %.3f dB, ganancia máxima: %.3f\n", worst, maxGain);
    check (worst < 0.5, "el filtro digital sigue al circuito resuelto por análisis nodal (< 0,5 dB entre 40 Hz y 10 kHz)");
    check (maxGain <= 1.0001, "red pasiva: nunca amplifica");

    // Proceso en el tiempo: la respuesta medida coincide con la calculada
    fx::ToneStack ts;
    ts.setValues (fx::tonestacks::british);
    ts.prepare (192000.0);
    ts.setControls (0.5, 0.5, 0.5);
    double peak = 0.0;
    for (int i = 0; i < 192000; ++i)
    {
        const double y = ts.process (std::sin (2.0 * pi * 1000.0 * i / 192000.0));
        if (i > 96000) peak = std::max (peak, std::abs (y));
    }
    check (std::abs (dB (peak) - dB (std::abs (ts.digitalResponse (1000.0)))) < 0.05, "la respuesta en el tiempo coincide con la calculada");
}

//==============================================================================
double thdOf (const std::vector<double>& spec, int fundamentalBin)
{
    double harm = 0.0;
    for (int b = 2 * fundamentalBin; b < (int) spec.size(); b += fundamentalBin) harm += spec[(size_t) b];
    return std::sqrt (harm / spec[(size_t) fundamentalBin]);
}

void testOverdrive()
{
    std::printf ("\n2. Overdrive: distorsión según el control Drive (1 kHz, 20 mV)\n");
    const double fs = 192000.0;
    const int order = 15, n = 1 << order, bin = 171;      // ~1002 Hz
    const double f0 = bin * fs / n;
    double thd[3] {}, last = 0.0;
    bool finite = true;
    int idx = 0;

    for (double drive : { 0.0, 0.5, 1.0 })
    {
        fx::Overdrive od;
        od.prepare (fs);
        od.setControls (drive, 0.5, 0.7);
        od.reset();
        auto x = sine (f0, fs, 0.02, (size_t) (2 * n));
        double peak = 0.0;
        for (auto& v : x) { v = (float) od.process (v); finite = finite && std::isfinite (v); peak = std::max (peak, (double) std::abs (v)); }
        thd[idx] = thdOf (powerSpectrum (x.data() + n, order), bin);
        std::printf ("   drive %.1f: THD %5.1f %%, pico de salida %.2f V\n", drive, 100.0 * thd[idx], peak);
        last = peak;
        ++idx;
    }

    check (finite, "salida siempre finita");
    check (thd[0] < thd[1] && thd[1] < thd[2], "la distorsión crece con Drive");
    check (thd[0] < 0.03 && thd[2] > 0.10, "al mínimo casi limpio (< 3 %), a tope satura (> 10 %)");
    check (last < 1.5, "el recorte de diodos limita el nivel");
}

//==============================================================================
void testAliasing()
{
    std::printf ("\n3. Aliasing audible (< 20 kHz): ampli High Gain, ganancia 0.8, sin pantalla\n");
    const double fs = 48000.0;
    const int order = 16, n = 1 << order;
    double alias[2][3] {};
    const int bins[2] { 1699, 6827 };       // ~1244 Hz (traste 24 de la 1ª cuerda) y ~5 kHz (caso extremo)

    for (int t = 0; t < 2; ++t)
        for (int q = 0; q < 3; ++q)
        {
            const int bin = bins[t];
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            auto p = cleanParams();
            p.ampOn = true; p.ampModel = 2; p.ampGain = 0.8f; p.quality = q;
            auto x = sine (bin * fs / n, fs, 0.25, (size_t) (2 * n));
            runChain (chain, x, p);
            const auto spec = powerSpectrum (x.data() + n, order);

            // Solo se cuenta la banda audible (< 20 kHz): por encima queda la banda de
            // transición del filtro de sobremuestreo, que no se oye.
            const int audible = (int) (20000.0 * n / fs);
            double total = 0.0, legit = 0.0;
            for (int b = 1; b < audible; ++b) total += spec[(size_t) b];
            for (int b = bin; b < audible - 1; b += bin)
                for (int k = -1; k <= 1; ++k) legit += spec[(size_t) (b + k)];

            double fullTotal = 0.0, fullLegit = 0.0;
            for (size_t b = 1; b < spec.size(); ++b) fullTotal += spec[b];
            for (int b = bin; b < n / 2 - 1; b += bin)
                for (int k = -1; k <= 1; ++k) fullLegit += spec[(size_t) (b + k)];

            alias[t][q] = 10.0 * std::log10 (std::max (total - legit, 1e-30) / total);
            std::printf ("   tono de %4.0f Hz, sobremuestreo %dx: aliasing audible %6.1f dB (contando hasta 24 kHz: %6.1f dB)\n",
                         bin * fs / n, 2 << q, alias[t][q], 10.0 * std::log10 (std::max (fullTotal - fullLegit, 1e-30) / fullTotal));
        }

    check (alias[0][1] < alias[0][0] && alias[0][2] < alias[0][1], "más sobremuestreo = menos aliasing");
    check (alias[0][1] < -50.0, "nota más aguda de la guitarra en calidad Normal (4x): aliasing por debajo de -50 dB");
}

//==============================================================================
void testLatency()
{
    std::printf ("\n4. Latencia añadida por el procesado\n");
    const double fs = 48000.0;
    bool ok = true;

    for (int q = 0; q < 3; ++q)
    {
        fx::GuitarChain chain;
        chain.prepare (fs, 64);
        auto p = cleanParams();
        p.quality = q;
        std::vector<float> x (4096, 0.0f);
        x[1000] = 1.0f;
        runChain (chain, x, p);
        const int peak = (int) (std::max_element (x.begin(), x.end(), [] (float a, float b) { return std::abs (a) < std::abs (b); }) - x.begin()) - 1000;
        const float reported = chain.getLatencySamples (q);
        std::printf ("   %dx: declarada %.2f muestras (%.3f ms), pico del impulso a %d muestras\n",
                     2 << q, reported, 1000.0 * reported / fs, peak);
        ok = ok && reported < 8.0f && std::abs (peak - reported) < 3.0f;
    }

    check (ok, "menos de 8 muestras (0,17 ms) y coincide con la declarada al DAW");
}

//==============================================================================
void testCpu()
{
    std::printf ("\n5. Coste de CPU (todos los pedales encendidos a la vez, bloques de 64 muestras a 48 kHz)\n");
    const double fs = 48000.0, seconds = 10.0;
    double factor[3] {};

    for (int q = 0; q < 3; ++q)
    {
        fx::GuitarChain chain;
        chain.prepare (fs, 64);
        fx::ChainParams p;
        p.odOn = true; p.ampOn = true; p.ampModel = 2; p.ampGain = 0.7f; p.cabOn = true; p.gateOn = true; p.quality = q;
        p.compOn = p.distOn = p.fuzzOn = p.chorusOn = p.delayOn = p.reverbOn = true;
        p.wahOn = p.octOn = p.phaserOn = p.eqOn = p.flangerOn = p.tremOn = p.bpreOn = true;
        auto x = sine (196.0, fs, 0.3, (size_t) (fs * seconds));
        const auto t0 = std::chrono::steady_clock::now();
        runChain (chain, x, p);
        const double elapsed = std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count();
        factor[q] = seconds / elapsed;
        std::printf ("   %dx: %.1f veces más rápido que tiempo real (%.1f %% de un núcleo)\n", 2 << q, factor[q], 100.0 / factor[q]);
    }

    {
        // Modo Mínimo: sin sobremuestreo
        fx::GuitarChain chain;
        chain.prepare (fs, 64);
        fx::ChainParams p;
        p.odOn = true; p.ampOn = true; p.ampModel = 2; p.ampGain = 0.7f; p.cabOn = true; p.gateOn = true; p.quality = -1;
        p.compOn = p.distOn = p.fuzzOn = p.chorusOn = p.delayOn = p.reverbOn = true;
        p.wahOn = p.octOn = p.phaserOn = p.eqOn = p.flangerOn = p.tremOn = true;
        auto x = sine (196.0, fs, 0.3, (size_t) (fs * seconds));
        const auto t0 = std::chrono::steady_clock::now();
        runChain (chain, x, p);
        const double elapsed = std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count();
        double peak = 0.0;
        for (size_t i = x.size() / 2; i < x.size(); ++i) peak = std::max (peak, (double) std::abs (x[i]));
        std::printf ("   1x (Mínimo): %.1f veces más rápido que tiempo real (%.1f %% de un núcleo), latencia %.2f muestras\n",
                     seconds / elapsed, 100.0 * elapsed / seconds, chain.getLatencySamples (-1));
        check (seconds / elapsed > factor[0] && peak > 0.01 && chain.getLatencySamples (-1) == 0.0f,
               "el modo Mínimo suena, gasta menos que Eco y no añade latencia");
    }

    check (factor[1] > 4.0, "calidad Normal usa menos del 25 % de un núcleo en esta máquina");
}

//==============================================================================
void testTuner()
{
    std::printf ("\n6. Afinador\n");
    double worst = 0.0, worstHz = 0.0, worstFs = 0.0;
    bool detected = true;

    for (double fs : { 44100.0, 48000.0, 96000.0 })
        for (double f : { 41.20, 73.42, 82.41, 110.0, 146.83, 196.0, 246.94, 329.63, 659.26, 987.77 })
        {
            fx::PitchTracker tracker;
            tracker.prepare (fs);
            std::vector<float> x ((size_t) (fs * 0.5));
            for (size_t i = 0; i < x.size(); ++i)
            {
                double v = 0.0;
                for (int h = 1; h <= 6; ++h)
                    v += (h == 1 ? 0.6 : 1.0 / h) * std::sin (2.0 * pi * f * h * (double) i / fs + 0.7 * h);
                x[i] = (float) (0.1 * v);
            }
            for (size_t pos = 0; pos < x.size(); pos += 64) tracker.push (x.data() + pos, (int) std::min ((size_t) 64, x.size() - pos));
            const double got = tracker.detect();
            if (got <= 0.0) { detected = false; std::printf ("   %.2f Hz a %.0f Hz: no detectada\n", f, fs); continue; }
            const double cents = std::abs (1200.0 * std::log2 (got / f));
            if (cents > worst) { worst = cents; worstHz = f; worstFs = fs; }
        }

    fx::PitchTracker silent;
    silent.prepare (48000.0);
    std::vector<float> zeros (48000, 0.0f);
    silent.push (zeros.data(), (int) zeros.size());

    std::printf ("   error máximo: %.2f cents (en %.2f Hz a %.0f Hz; probado de 41 a 988 Hz, a 44,1 / 48 / 96 kHz)\n", worst, worstHz, worstFs);
    check (detected, "detecta todas las notas");
    check (worst < 2.0, "precisión mejor que 2 cents");
    check (silent.detect() == 0.0f, "en silencio no inventa notas");
}

//==============================================================================
void testGate()
{
    std::printf ("\n7. Puerta de ruido\n");
    const double fs = 48000.0;
    auto p = cleanParams();
    p.gateOn = true; p.gateThresholdDb = -60.0f;

    std::mt19937 rng (1);
    std::uniform_real_distribution<float> dist (-1.0f, 1.0f);

    fx::GuitarChain chain;
    chain.prepare (fs, 64);
    std::vector<float> noise (48000);
    for (auto& v : noise) v = dist (rng) * 0.0001f;                       // ruido a -80 dB
    runChain (chain, noise, p);
    double peak = 0.0;
    for (size_t i = 24000; i < noise.size(); ++i) peak = std::max (peak, (double) std::abs (noise[i]));
    std::printf ("   ruido de -80 dB con umbral en -60 dB: sale a %.1f dB\n", dB (peak));
    check (peak < 1e-6, "cierra con el ruido de fondo");

    auto tone = sine (220.0, fs, 0.1, 48000);
    runChain (chain, tone, p);
    peak = 0.0;
    for (size_t i = 24000; i < tone.size(); ++i) peak = std::max (peak, (double) std::abs (tone[i]));
    check (std::abs (dB (peak) - dB (0.1)) < 0.2, "deja pasar la guitarra sin cambiar el nivel");

    // Después de haber estado abierta tiene que volver a cerrarse, también con continua en la entrada
    std::vector<float> tail (48000);
    for (auto& v : tail) v = dist (rng) * 0.0001f + 0.001f;              // ruido de -80 dB + continua de -60 dB
    runChain (chain, tail, p);
    peak = 0.0;
    for (size_t i = 36000; i < tail.size(); ++i) peak = std::max (peak, (double) std::abs (tail[i]));
    std::printf ("   tras una nota, con ruido y continua de -60 dB: sale a %.1f dB\n", dB (peak));
    check (peak < 1e-5, "se vuelve a cerrar tras una nota aunque haya continua en la entrada");
}

//==============================================================================
void testLevels()
{
    std::printf ("\n8. Niveles de salida por modelo (La 220 Hz a -12 dBFS, controles a la mitad)\n");
    const double fs = 48000.0;
    bool ok = true;

    for (int model = 0; model < fx::voicings::count; ++model)
        for (float gain : { 0.2f, 0.5f, 0.9f })
        {
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            fx::ChainParams p;
            p.gateOn = false; p.ampModel = model; p.ampGain = gain;
            const int order = 15, n = 1 << order, bin = 150;
            auto x = sine (bin * fs / n, fs, 0.25, (size_t) (2 * n));
            runChain (chain, x, p);
            double peak = 0.0, sum = 0.0;
            for (int i = n; i < 2 * n; ++i) { peak = std::max (peak, (double) std::abs (x[(size_t) i])); sum += (double) x[(size_t) i] * x[(size_t) i]; }
            const double thd = thdOf (powerSpectrum (x.data() + n, order), bin);
            std::printf ("   %-15s gain %.1f: pico %6.1f dBFS, RMS %6.1f dBFS, THD %5.1f %%\n",
                         fx::voicings::all[model]->name, gain, dB (peak), dB (std::sqrt (sum / n)), 100.0 * thd);
            ok = ok && peak < 1.0 && dB (peak) > -30.0;
        }

    check (ok, "todos los modelos salen entre -30 y 0 dBFS (sin saturar la salida)");

    // El motor de circuito tiene que comportarse como una válvula: en limpio domina el 2.º armónico
    // (asimetría del triodo) y la distorsión crece de forma gradual con la ganancia, no de golpe
    {
        const int order = 15, n = 1 << order, bin = 150;
        double second[2] {}, third[2] {}, thdByGain[2][3] {};

        for (int engine = 0; engine < 2; ++engine)
        {
            int g = 0;
            for (float gain : { 0.3f, 0.5f, 0.7f })
            {
                fx::GuitarChain chain;
                chain.prepare (fs, 64);
                fx::ChainParams p;
                p.gateOn = false; p.cabOn = false; p.ampModel = 0; p.ampGain = gain; p.ampEngine = engine;
                auto x = sine (bin * fs / n, fs, 0.1, (size_t) (2 * n));
                runChain (chain, x, p);
                const auto spec = powerSpectrum (x.data() + n, order);
                thdByGain[engine][g++] = thdOf (spec, bin);
                if (gain == 0.3f)
                {
                    second[engine] = 10.0 * std::log10 (spec[(size_t) (2 * bin)] / spec[(size_t) bin]);
                    third[engine]  = 10.0 * std::log10 (spec[(size_t) (3 * bin)] / spec[(size_t) bin]);
                }
            }
        }

        std::printf ("   Clean American en limpio: circuito 2.º armónico %.1f dB, 3.º %.1f dB; clásico 2.º %.1f dB, 3.º %.1f dB\n",
                     second[0], third[0], second[1], third[1]);
        check (second[0] > third[0] + 6.0, "motor de circuito: en limpio domina el 2.º armónico, como en una válvula");
        check (thdByGain[0][0] < thdByGain[0][1] && thdByGain[0][1] < thdByGain[0][2], "motor de circuito: la distorsión crece de forma gradual con la ganancia");
    }

    // La etapa de potencia tiene un lazo de realimentación: con cualquier ajuste, un impulso
    // pequeño tiene que apagarse solo (si el lazo ganase más de 1 en alguna frecuencia, oscilaría)
    {
        bool stable = true;
        double worst = 0.0;

        for (double rate : { 88200.0, 192000.0, 384000.0 })
            for (double feedback : { 0.0, 0.5, 0.9, 1.0 })
                for (bool bassSpeaker : { false, true })
                    for (double presence : { 0.0, 0.8 })
                    {
                        fx::PowerStage stage;
                        stage.prepare (rate);
                        stage.setCharacter (feedback, 0.2, bassSpeaker);
                        stage.setPresence (presence);
                        double tail = 0.0;
                        const int n = (int) rate;
                        for (int i = 0; i < n; ++i)
                        {
                            const double y = stage.process (i == 0 ? 1e-3 : 0.0);
                            if (! std::isfinite (y)) { stable = false; break; }
                            if (i > n / 2) tail = std::max (tail, std::abs (y));
                        }
                        worst = std::max (worst, tail);
                        stable = stable && tail < 1e-9;
                    }

        std::printf ("   etapa de potencia: resto de un impulso al cabo de 0,5 s, el peor caso %.1e\n", worst);
        check (stable, "motor de circuito: el lazo de realimentación de la etapa de potencia es estable con cualquier ajuste");
    }
}

//==============================================================================
void testStability()
{
    std::printf ("\n9. Estabilidad con controles aleatorios y señal extrema\n");
    const double fs = 44100.0;
    fx::GuitarChain chain;
    chain.prepare (fs, 256);
    std::mt19937 rng (7);
    std::uniform_real_distribution<float> u (0.0f, 1.0f);
    std::vector<float> block (256), left (256), right (256);
    bool finite = true;
    float peak = 0.0f;

    for (int b = 0; b < 4000; ++b)
    {
        fx::ChainParams p;
        p.inputGainDb = -24.0f + 48.0f * u (rng);
        p.gateOn = u (rng) > 0.5f; p.gateThresholdDb = -90.0f + 70.0f * u (rng);
        p.odOn = u (rng) > 0.3f; p.odDrive = u (rng); p.odTone = u (rng); p.odLevel = u (rng);
        p.ampOn = u (rng) > 0.2f; p.ampModel = (int) (u (rng) * (fx::voicings::count - 0.01f));
        p.odModel = (int) (u (rng) * (fx::overdrives::count - 0.01f)); p.distModel = (int) (u (rng) * (fx::distortions::count - 0.01f)); p.fuzzModel = (int) (u (rng) * (fx::fuzzes::count - 0.01f)); p.cabModel = (int) (u (rng) * 4.99f);
        p.ampGain = u (rng); p.ampBass = u (rng); p.ampMid = u (rng); p.ampTreble = u (rng); p.ampPresence = u (rng); p.ampMaster = u (rng);
        p.cabOn = u (rng) > 0.3f; p.quality = (int) (u (rng) * 2.99f);
        p.compOn = u (rng) > 0.5f; p.compSustain = u (rng); p.compAttack = u (rng); p.compLevel = u (rng);
        p.distOn = u (rng) > 0.5f; p.distGain = u (rng); p.distTone = u (rng); p.distLevel = u (rng);
        p.fuzzOn = u (rng) > 0.5f; p.fuzzAmount = u (rng); p.fuzzTone = u (rng); p.fuzzLevel = u (rng);
        p.chorusOn = u (rng) > 0.5f; p.chorusRate = u (rng); p.chorusDepth = u (rng); p.chorusMix = u (rng);
        p.delayOn = u (rng) > 0.5f; p.delayTimeMs = 20.0f + 1480.0f * u (rng); p.delayFeedback = u (rng); p.delayMix = u (rng);
        p.reverbOn = u (rng) > 0.5f; p.reverbSize = u (rng); p.reverbMix = u (rng);
        p.wahOn = u (rng) > 0.5f; p.wahMode = u (rng) > 0.5f ? 1 : 0; p.wahPosition = u (rng); p.wahQ = u (rng);
        p.octOn = u (rng) > 0.5f; p.octSub = u (rng); p.octDry = u (rng);
        p.bpreOn = u (rng) > 0.5f; p.bpreModel = u (rng) > 0.5f ? 1 : 0; p.bpreDrive = u (rng); p.bpreBlend = u (rng);
        p.bpreBass = 24.0f * u (rng) - 12.0f; p.bpreMid = 24.0f * u (rng) - 12.0f; p.bpreMidFreq = u (rng); p.bpreTreble = 24.0f * u (rng) - 12.0f; p.bpreLevel = u (rng);
        p.phaserOn = u (rng) > 0.5f; p.phaserRate = u (rng); p.phaserDepth = u (rng); p.phaserFeedback = u (rng);
        p.eqOn = u (rng) > 0.5f; for (auto& band : p.eqBands) band = 24.0f * u (rng) - 12.0f;
        p.delayModel = u (rng) > 0.5f ? 1 : 0; p.reverbModel = u (rng) > 0.5f ? 1 : 0; p.looperOn = u (rng) > 0.5f; p.looperLevel = u (rng);
        if (b % 97 == 0) chain.getLooper().pressMain();
        p.flangerOn = u (rng) > 0.5f; p.flangerRate = u (rng); p.flangerDepth = u (rng); p.flangerFeedback = u (rng);
        p.tremOn = u (rng) > 0.5f; p.tremRate = u (rng); p.tremDepth = u (rng);

        const int n = 1 + (int) (u (rng) * 255.0f);
        const float amp = (b % 50 == 0) ? 4.0f : 0.5f;
        p.outputDb = 12.0f * u (rng);
        for (int i = 0; i < n; ++i) block[(size_t) i] = amp * (2.0f * u (rng) - 1.0f);
        chain.process (block.data(), left.data(), right.data(), n, p);
        for (int i = 0; i < n; ++i)
        {
            finite = finite && std::isfinite (left[(size_t) i]) && std::isfinite (right[(size_t) i]);
            peak = std::max ({ peak, std::abs (left[(size_t) i]), std::abs (right[(size_t) i]) });
        }
    }

    std::printf ("   pico máximo de salida: %.2f\n", peak);
    check (finite, "nunca produce NaN ni infinitos");
    check (peak <= 1.0f, "la salida nunca pasa de 0 dBFS, ni con todo al máximo");
}

//==============================================================================
void testPedals()
{
    std::printf ("\n10. Pedales nuevos\n");
    const double fs = 48000.0;
    const int order = 15, n = 1 << order, bin = 300;          // ~439 Hz
    const double f0 = bin * fs / n;

    // Compresor: una señal 20 dB más fuerte debe salir bastante menos de 20 dB más fuerte
    {
        double outDb[2] {};
        int i = 0;
        for (double amp : { 0.02, 0.2 })
        {
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            auto p = cleanParams();
            p.compOn = true; p.compSustain = 0.7f;
            auto x = sine (f0, fs, amp, (size_t) (2 * n));
            runChain (chain, x, p);
            double peak = 0.0;
            for (int k = n; k < 2 * n; ++k) peak = std::max (peak, (double) std::abs (x[(size_t) k]));
            outDb[i++] = dB (peak);
        }
        std::printf ("   compresor: +20 dB a la entrada dan +%.1f dB a la salida\n", outDb[1] - outDb[0]);
        check (outDb[1] - outDb[0] > 3.0 && outDb[1] - outDb[0] < 8.0, "compresor: relación cercana a 4:1");
    }

    // Todos los modelos de overdrive, distorsión y fuzz: saturan más al subir el control,
    // están acotados y con poco aliasing audible en calidad Normal
    struct Case { const char* kind; int type; int model; const char* name; };
    std::vector<Case> cases;
    for (int m = 0; m < fx::overdrives::count; ++m)  cases.push_back ({ "overdrive", 0, m, fx::overdrives::all[m]->name });
    for (int m = 0; m < fx::distortions::count; ++m) cases.push_back ({ "distorsión", 1, m, fx::distortions::all[m]->name });
    for (int m = 0; m < fx::fuzzes::count; ++m)      cases.push_back ({ "fuzz", 2, m, fx::fuzzes::all[m]->name });
    bool pedalsOk = true;

    for (auto& c : cases)
    {
        double thd[2] {}, peak = 0.0, alias = 0.0;
        int i = 0;
        for (float amount : { 0.0f, 1.0f })
        {
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            auto p = cleanParams();
            p.odOn = c.type == 0; p.distOn = c.type == 1; p.fuzzOn = c.type == 2;
            p.odModel = p.distModel = p.fuzzModel = c.model;
            p.odDrive = p.distGain = p.fuzzAmount = amount; p.quality = 1;
            auto x = sine (f0, fs, 0.1, (size_t) (2 * n));
            runChain (chain, x, p);
            const auto spec = powerSpectrum (x.data() + n, order);
            thd[i++] = thdOf (spec, bin);
            for (int k = n; k < 2 * n; ++k) peak = std::max (peak, (double) std::abs (x[(size_t) k]));

            const int audible = (int) (20000.0 * n / fs);
            double total = 0.0, legit = 0.0;
            for (int b = 1; b < audible; ++b) total += spec[(size_t) b];
            for (int b = bin; b < audible - 1; b += bin) for (int k = -1; k <= 1; ++k) legit += spec[(size_t) (b + k)];
            alias = std::max (alias == 0.0 ? -300.0 : alias, 10.0 * std::log10 (std::max (total - legit, 1e-30) / total));
        }
        const bool ok = thd[1] > thd[0] && thd[1] > 0.08 && peak < 1.0 && alias < -50.0;
        std::printf ("   %-10s %-16s THD %5.1f %% -> %5.1f %%, pico %.2f, aliasing audible %6.1f dB %s\n",
                     c.kind, c.name, 100.0 * thd[0], 100.0 * thd[1], peak, alias, ok ? "" : "  <-- FALLO");
        pedalsOk = pedalsOk && ok;
    }
    check (pedalsOk, "todos los modelos saturan más al subir el control, con nivel acotado y aliasing < -50 dB");

    // Delay: un impulso se repite al tiempo indicado, con la mezcla y la realimentación indicadas
    {
        fx::GuitarChain chain;
        chain.prepare (fs, 64);
        auto p = cleanParams();
        p.delayOn = true; p.delayTimeMs = 250.0f; p.delayMix = 0.5f; p.delayFeedback = 0.5f;
        std::vector<float> x (48000, 0.0f);
        x[100] = 1.0f;
        runChain (chain, x, p);
        const int latency = (int) std::lround (chain.getLatencySamples (p.quality));
        auto peakNear = [&] (int centre) { float m = 0.0f; int at = 0; for (int k = centre - 40; k < centre + 40; ++k) if (std::abs (x[(size_t) k]) > m) { m = std::abs (x[(size_t) k]); at = k; } return std::pair<float, int> (m, at); };
        const auto dry = peakNear (100 + latency), first = peakNear (100 + latency + 12000), second = peakNear (100 + latency + 24000);
        std::printf ("   delay de 250 ms: primera repetición a %.1f ms (nivel %.2f), segunda a nivel %.2f\n",
                     1000.0 * (first.second - dry.second) / fs, first.first / dry.first, second.first / dry.first);
        check (std::abs (first.second - dry.second - 12000) <= 2, "delay: la repetición llega al tiempo exacto");
        check (first.first / dry.first > 0.3 && second.first < first.first && second.first > 0.0f, "delay: las repeticiones decaen");
    }

    // Chorus y reverb: estéreo real, y la reverb deja cola que se apaga
    {
        fx::GuitarChain chain;
        chain.prepare (fs, 64);
        auto p = cleanParams();
        p.chorusOn = true;
        auto x = sine (f0, fs, 0.2, 48000);
        std::vector<float> right;
        runChain (chain, x, p, 64, &right);
        double diff = 0.0, peak = 0.0;
        for (size_t k = 24000; k < x.size(); ++k) { diff = std::max (diff, (double) std::abs (x[k] - right[k])); peak = std::max (peak, (double) std::abs (x[k])); }
        std::printf ("   chorus: diferencia máxima entre canales %.3f, pico %.3f\n", diff, peak);
        check (diff > 0.01 && peak < 0.3, "chorus: salida estéreo sin subir el nivel");
    }
    {
        fx::GuitarChain chain;
        chain.prepare (fs, 64);
        auto p = cleanParams();
        p.reverbOn = true; p.reverbSize = 0.6f; p.reverbMix = 0.5f;
        std::vector<float> x (4 * 48000, 0.0f);
        for (int k = 0; k < 4800; ++k) x[(size_t) k] = (float) (0.3 * std::sin (2.0 * pi * 440.0 * k / fs));
        runChain (chain, x, p);
        auto rms = [&] (int from, int to) { double sum = 0.0; for (int k = from; k < to; ++k) sum += (double) x[(size_t) k] * x[(size_t) k]; return std::sqrt (sum / (to - from)); };
        const double early = rms (9600, 19200), late = rms (3 * 48000, 4 * 48000);
        std::printf ("   reverb: cola a 0,2-0,4 s %.1f dB; a 3-4 s %.1f dB\n", dB (early), dB (late));
        check (early > 1e-3 && late < 0.1 * early, "reverb: deja cola y se apaga");
    }
}

//==============================================================================
void testSecondBatch()
{
    std::printf ("\n14. Reverb de muelles, eco de cinta y looper\n");
    const double fs = 48000.0;

    // Reverb de muelles: deja cola, se apaga, es estéreo y no dispara el nivel
    {
        fx::GuitarChain chain;
        chain.prepare (fs, 64);
        auto p = cleanParams();
        p.reverbOn = true; p.reverbModel = 1; p.reverbSize = 0.6f; p.reverbMix = 0.5f;
        std::vector<float> x (5 * 48000, 0.0f), right;
        for (int k = 0; k < 4800; ++k) x[(size_t) k] = (float) (0.3 * std::sin (2.0 * pi * 440.0 * k / fs));
        runChain (chain, x, p, 64, &right);
        auto rms = [&] (int from, int to) { double sum = 0.0; for (int k = from; k < to; ++k) sum += (double) x[(size_t) k] * x[(size_t) k]; return std::sqrt (sum / (to - from)); };
        const double early = rms (9600, 19200), late = rms (4 * 48000, 5 * 48000);
        double peak = 0.0, stereo = 0.0;
        for (size_t k = 0; k < x.size(); ++k) { peak = std::max (peak, (double) std::abs (x[k])); stereo = std::max (stereo, (double) std::abs (x[k] - right[k])); }
        std::printf ("   muelles: cola a 0,2-0,4 s %.1f dB; a 4-5 s %.1f dB; pico %.2f\n", dB (early), dB (late), peak);
        check (early > 1e-3 && late < 0.05 * early && stereo > 1e-3 && peak < 0.6, "la reverb de muelles deja cola estéreo, se apaga y no dispara el nivel");
    }

    // Eco de cinta: las repeticiones llegan a su tiempo (con la pequeña fluctuación de la cinta) y cada vez más oscuras
    {
        const int order = 13, n = 1 << order;
        auto run = [&] (int model)
        {
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            auto p = cleanParams();
            p.delayOn = true; p.delayModel = model; p.delayTimeMs = 300.0f; p.delayMix = 1.0f; p.delayFeedback = 0.6f;
            std::vector<float> x (96000, 0.0f);
            std::mt19937 rng (5);
            std::uniform_real_distribution<float> noise (-0.3f, 0.3f);
            for (int k = 2000; k < 2000 + 2400; ++k) x[(size_t) k] = noise (rng);       // ráfaga de ruido de 50 ms
            runChain (chain, x, p);
            return x;
        };
        auto brightness = [&] (const std::vector<float>& x, int start)
        {
            const auto spec = powerSpectrum (x.data() + start, order);
            double low = 0.0, high = 0.0;
            for (int b = 1; b < n / 2; ++b) (b * fs / n < 2000.0 ? low : high) += spec[(size_t) b];
            return 10.0 * std::log10 (std::max (high, 1e-30) / std::max (low, 1e-30));
        };
        const auto analog = run (0), tape = run (1);
        const int first = 2000 + 14400 - 600, second = first + 14400;
        double energy = 0.0;
        for (int k = first; k < first + 4000; ++k) energy += (double) tape[(size_t) k] * tape[(size_t) k];
        std::printf ("   brillo (agudos frente a graves) de la 1.ª y 2.ª repetición: analógico %.1f / %.1f dB, cinta %.1f / %.1f dB\n",
                     brightness (analog, first), brightness (analog, second), brightness (tape, first), brightness (tape, second));
        check (energy > 1e-3 && brightness (tape, first) < brightness (analog, first) - 2.0 && brightness (tape, second) < brightness (tape, first) - 1.0,
               "el eco de cinta repite a su tiempo, más oscuro que el analógico y oscureciéndose en cada vuelta");
    }

    // Looper: graba una frase, la repite idéntica, admite capas y se borra
    {
        fx::GuitarChain chain;
        chain.prepare (fs, 64);
        auto p = cleanParams();
        p.looperOn = true; p.looperLevel = 1.0f;
        auto& looper = chain.getLooper();
        auto play = [&] (double hz, int samples) { auto x = hz > 0.0 ? sine (hz, fs, 0.1, (size_t) samples) : std::vector<float> ((size_t) samples, 0.0f); runChain (chain, x, p); return x; };

        looper.pressMain();
        play (220.0, 48000);                                    // graba 1 s
        looper.pressMain();                                     // cierra el bucle y reproduce
        const auto firstPass = play (0.0, 48000), secondPass = play (0.0, 48000);
        double repeatError = 0.0, loopPeak = 0.0;
        // Se saltan las primeras muestras: ahí todavía sale la cola de la nota por la latencia del sobremuestreo
        for (size_t k = 256; k < firstPass.size(); ++k) { repeatError = std::max (repeatError, (double) std::abs (firstPass[k] - secondPass[k])); loopPeak = std::max (loopPeak, (double) std::abs (firstPass[k])); }
        check (looper.getState() == fx::Looper::State::playing && std::abs (looper.getLengthSeconds() - 1.0) < 0.01 && loopPeak > 0.09 && repeatError < 1e-6,
               "el looper graba un segundo y lo repite idéntico en cada vuelta");

        looper.pressMain();                                     // sobregrabar
        play (330.0, 48000);
        looper.pressMain();                                     // vuelve a reproducir
        const auto layered = play (0.0, 48000);
        const int order = 15, n = 1 << order;
        const auto spec = powerSpectrum (layered.data(), order);
        auto level = [&] (double hz) { return spec[(size_t) std::lround (hz * n / fs)]; };
        check (level (220.0) > 100.0 * level (275.0) && level (330.0) > 100.0 * level (275.0), "la capa nueva se suma a la anterior");

        p.looperOn = false;
        const auto muted = play (0.0, 9600);
        double mutedPeak = 0.0;
        for (float v : muted) mutedPeak = std::max (mutedPeak, (double) std::abs (v));
        p.looperOn = true;
        looper.pressStop();
        play (0.0, 4800);
        const auto stopped = play (0.0, 9600);
        double stoppedPeak = 0.0;
        for (float v : stopped) stoppedPeak = std::max (stoppedPeak, (double) std::abs (v));
        looper.pressClear();
        play (0.0, 4800);
        check (mutedPeak < 1e-6 && stoppedPeak < 1e-6 && looper.getState() == fx::Looper::State::empty && looper.getLengthSeconds() == 0.0,
               "apagado o parado no suena, y borrar lo deja vacío");
    }
}

//==============================================================================
void testBassPreamp()
{
    std::printf ("\n15. Previo de bajo\n");
    const double fs = 48000.0;
    const int order = 15, n = 1 << order;
    auto binOf = [&] (double hz) { return (int) std::lround (hz * n / fs); };

    auto spectrum = [&] (const fx::ChainParams& p, double hz, double amp)
    {
        fx::GuitarChain chain;
        chain.prepare (fs, 64);
        auto x = sine (binOf (hz) * fs / n, fs, amp, (size_t) (2 * n));
        runChain (chain, x, p);
        return powerSpectrum (x.data() + n, order);
    };

    auto params = [] (int model, float drive, float blend)
    {
        auto p = cleanParams();
        p.bpreOn = true; p.bpreModel = model; p.bpreDrive = drive; p.bpreBlend = blend;
        p.bpreLevel = 0.7071f;      // nivel unidad (2 * 0,7071^2 = 1)
        return p;
    };

    bool satOk = true, cleanOk = true, aliasOk = true;

    for (int model = 0; model < 2; ++model)
    {
        const int bin = binOf (110.0);
        const double thdLow = thdOf (spectrum (params (model, 0.1f, 1.0f), 110.0, 0.1), bin);
        const auto hot = spectrum (params (model, 1.0f, 1.0f), 110.0, 0.1);
        const double thdHigh = thdOf (hot, bin);

        // Con Blend a cero sale la señal limpia: sin armónicos y al mismo nivel
        const auto dry = spectrum (params (model, 1.0f, 0.0f), 110.0, 0.1);
        const double dryThd = thdOf (dry, bin);
        const double dryLevel = 10.0 * std::log10 (dry[(size_t) bin]) - 10.0 * std::log10 (spectrum (cleanParams(), 110.0, 0.1)[(size_t) bin]);

        const int audible = (int) (20000.0 * n / fs);
        double total = 0.0, legit = 0.0;
        const auto treble = spectrum (params (model, 1.0f, 1.0f), 1244.0, 0.1);
        const int tb = binOf (1244.0);
        for (int b = 1; b < audible; ++b) total += treble[(size_t) b];
        for (int b = tb; b < audible - 1; b += tb) for (int k = -1; k <= 1; ++k) legit += treble[(size_t) (b + k)];
        const double alias = 10.0 * std::log10 (std::max (total - legit, 1e-30) / total);

        std::printf ("   %s: THD %.1f %% -> %.1f %% con Drive; con Blend a 0: THD %.2f %%, nivel %+.2f dB; aliasing audible %.1f dB\n",
                     model == 0 ? "Cálido " : "Moderno", 100.0 * thdLow, 100.0 * thdHigh, 100.0 * dryThd, dryLevel, alias);
        satOk = satOk && thdHigh > thdLow && thdHigh > 0.1;
        cleanOk = cleanOk && dryThd < 0.001 && std::abs (dryLevel) < 0.2;
        aliasOk = aliasOk && alias < -50.0;
    }

    check (satOk, "previo de bajo: los dos modos saturan más al subir Drive");
    check (cleanOk, "previo de bajo: con Blend a cero sale la señal limpia, sin cambiar el nivel");
    check (aliasOk, "previo de bajo: aliasing audible por debajo de -50 dB a 4x");

    // Ecualizador del previo: graves, medios en la frecuencia elegida y agudos
    {
        auto eqLevel = [&] (fx::ChainParams p, double hz) { return 10.0 * std::log10 (spectrum (p, hz, 0.05)[(size_t) binOf (hz)]); };
        auto flat = params (0, 0.0f, 0.0f);
        auto boosted = flat;
        boosted.bpreBass = 9.0f; boosted.bpreMid = 9.0f; boosted.bpreTreble = 9.0f;
        boosted.bpreMidFreq = (float) (std::log (1000.0 / 250.0) / std::log (12.0));      // 1 kHz
        flat.bpreMidFreq = boosted.bpreMidFreq;
        const double low = eqLevel (boosted, 40.0) - eqLevel (flat, 40.0);
        const double midGain = eqLevel (boosted, 1000.0) - eqLevel (flat, 1000.0);
        const double high = eqLevel (boosted, 10000.0) - eqLevel (flat, 10000.0);
        std::printf ("   ecualizador a +9 dB: 40 Hz %+.1f dB, 1 kHz %+.1f dB, 10 kHz %+.1f dB\n", low, midGain, high);
        check (low > 7.0 && midGain > 7.0 && high > 7.0, "previo de bajo: graves, medios y agudos suben lo que marcan sus controles");
    }

    // Modo moderno: los graves no pasan por la distorsión, así que una nota grave sale limpia con Blend alto
    {
        const int bin = binOf (41.0);
        const double warmThd = thdOf (spectrum (params (0, 0.8f, 0.5f), 41.0, 0.15), bin);
        const double modernThd = thdOf (spectrum (params (1, 0.8f, 0.5f), 41.0, 0.15), bin);
        std::printf ("   Mi grave (41 Hz), Drive alto y Blend a la mitad: THD %.1f %% en Cálido, %.1f %% en Moderno\n", 100.0 * warmThd, 100.0 * modernThd);
        check (modernThd < warmThd, "previo de bajo moderno: los graves quedan más limpios que en el cálido");
    }
}

//==============================================================================
void testCleanBlend()
{
    std::printf ("\n16. Mezcla limpia en paralelo\n");
    const double fs = 48000.0;

    // Sin ampli ni pantalla, el camino "del ampli" es la misma señal limpia retrasada por el sobremuestreo,
    // así que las dos mitades del cruce deben sumar plano. (El retraso del sobremuestreo es de unas 5 muestras:
    // aun sin compensarlo, el error a 250 Hz sería de centésimas de dB, así que esto no lo pone a prueba.)
    {
        auto response = [&] (bool invert, int quality, double& worst, double& atCross)
        {
            worst = 0.0;
            atCross = 0.0;
            for (double hz : { 30.0, 60.0, 100.0, 150.0, 200.0, 250.0, 300.0, 400.0, 600.0, 1000.0, 3000.0 })
            {
                fx::GuitarChain chain;
                chain.prepare (fs, 64);
                auto p = cleanParams();
                p.quality = quality;
                p.blendAmount = 1.0f; p.blendCrossover = 250.0f; p.blendCleanDb = -9.0f; p.blendInvert = invert;  // -9 dB anula el ajuste interno
                auto x = sine (hz, fs, 0.1, 96000);
                runChain (chain, x, p);
                double peak = 0.0;
                for (size_t i = 48000; i < x.size(); ++i) peak = std::max (peak, (double) std::abs (x[i]));
                const double level = dB (peak / 0.1);
                worst = std::max (worst, std::abs (level));
                if (hz == 250.0) atCross = level;
            }
        };

        double worst8x = 0.0, cross8x = 0.0, worstInv = 0.0, crossInv = 0.0;
        response (false, 2, worst8x, cross8x);
        response (true, 2, worstInv, crossInv);
        std::printf ("   cruce a 250 Hz, calidad Alta: desviación máxima %.2f dB; con la fase invertida, %.1f dB en el cruce\n", worst8x, crossInv);
        check (worst8x < 0.5, "las dos mitades del cruce Linkwitz-Riley suman plano");
        check (crossInv < -20.0, "con la fase invertida se cancelan en el cruce, como debe ser");
    }

    // Con Blend a cero el sonido no cambia
    {
        auto p = cleanParams();
        p.ampOn = true; p.ampModel = 8; p.cabOn = true; p.cabModel = 3;
        auto a = sine (82.0, fs, 0.2, 48000), b = a;
        fx::GuitarChain c1, c2;
        c1.prepare (fs, 64); c2.prepare (fs, 64);
        runChain (c1, a, p);
        p.blendCrossover = 200.0f; p.blendInvert = true;       // ajustes que no deben notarse con Blend a 0
        runChain (c2, b, p);
        double diff = 0.0;
        for (size_t i = 0; i < a.size(); ++i) diff = std::max (diff, (double) std::abs (a[i] - b[i]));
        check (diff < 1e-6, "con Blend a cero la mezcla no cambia nada");
    }

    // Bajo distorsionado: con la mezcla, un Mi grave conserva la fundamental limpia
    {
        const int order = 15, n = 1 << order, bin = (int) std::lround (41.2 * n / fs);
        auto measure = [&] (float blendAmount, double& fundamentalDb, double& thd)
        {
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            auto p = cleanParams();
            p.ampOn = true; p.ampModel = 8; p.ampGain = 0.9f; p.cabOn = true; p.cabModel = 3;
            p.blendAmount = blendAmount; p.blendCrossover = 150.0f;
            auto x = sine (bin * fs / n, fs, 0.2, (size_t) (2 * n));
            runChain (chain, x, p);
            const auto spec = powerSpectrum (x.data() + n, order);
            fundamentalDb = 10.0 * std::log10 (spec[(size_t) bin]);
            thd = thdOf (spec, bin);
        };
        double f0, t0, f1, t1;
        measure (0.0f, f0, t0);
        measure (1.0f, f1, t1);
        std::printf ("   Bass Rock saturado, Mi grave: sin mezcla fundamental %.1f dB y THD %.0f %%; con mezcla %.1f dB y THD %.0f %%\n",
                     f0, 100.0 * t0, f1, 100.0 * t1);
        check (f1 > f0 + 3.0 && t1 < t0, "con la mezcla el bajo saturado recupera la fundamental y pierde distorsión en graves");
    }
}

//==============================================================================
void testCapturePedal()
{
    std::printf ("\n17. Pedal de captura antes del ampli\n");
    const double fs = 48000.0;
    const std::string path = std::string (EFFECTSUITE_TEST_DATA) + "/wavenet_a1_standard.nam";
    const int order = 15, n = 1 << order, bin = (int) std::lround (220.0 * n / fs);

    // Suena igual con cualquier calidad: dentro del sobremuestreo convierte a la frecuencia de la captura y de vuelta
    {
        double fund[4] {}, third[4] {};
        bool loaded = true;
        for (int q = -1; q <= 2; ++q)
        {
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            loaded = loaded && chain.loadPedalCapture (path).ok;
            auto p = cleanParams();
            p.capOn = true; p.quality = q;
            auto x = sine (bin * fs / n, fs, 0.1, (size_t) (3 * n));
            runChain (chain, x, p);
            const auto spec = powerSpectrum (x.data() + 2 * n, order);
            fund[q + 1] = 10.0 * std::log10 (spec[(size_t) bin]);
            third[q + 1] = 10.0 * std::log10 (spec[(size_t) (3 * bin)]);
        }
        std::printf ("   fundamental / 3.er armónico: 1x %.1f / %.1f, 2x %.1f / %.1f, 4x %.1f / %.1f, 8x %.1f / %.1f dB\n",
                     fund[0], third[0], fund[1], third[1], fund[2], third[2], fund[3], third[3]);
        bool same = loaded;
        for (int i = 1; i < 4; ++i) same = same && std::abs (fund[i] - fund[0]) < 0.5 && std::abs (third[i] - third[0]) < 1.5;
        check (same, "el pedal de captura suena igual en las cuatro calidades");
    }

    // Level y la propia ganancia de la captura: +6 dB de Level son +6 dB a la salida
    {
        auto level = [&] (float levelDb)
        {
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            chain.loadPedalCapture (path);
            auto p = cleanParams();
            p.capOn = true; p.capLevelDb = levelDb;
            auto x = sine (bin * fs / n, fs, 0.1, (size_t) (2 * n));
            runChain (chain, x, p);
            return 10.0 * std::log10 (powerSpectrum (x.data() + n, order)[(size_t) bin]);
        };
        const double diff = level (6.0f) - level (0.0f);
        std::printf ("   Level +6 dB: la salida sube %.2f dB\n", diff);
        check (std::abs (diff - 6.0) < 0.1, "el control Level del pedal de captura actúa como se espera");
    }

    // Coste: apagado no gasta nada; encendido con otra captura en el ampli, en tiempo real
    {
        auto cpu = [&] (bool pedalOn, bool ampCapture)
        {
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            chain.loadPedalCapture (path);
            if (ampCapture) chain.loadNeuralModel (path);
            auto p = cleanParams();
            p.capOn = pedalOn; p.ampOn = ampCapture; p.cabOn = true;
            auto x = sine (196.0, fs, 0.2, (size_t) (fs * 5.0));
            const auto t0 = std::chrono::steady_clock::now();
            runChain (chain, x, p);
            return 100.0 * std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count() / 5.0;
        };
        fx::GuitarChain empty;
        empty.prepare (fs, 64);
        auto p = cleanParams();
        p.cabOn = true;
        auto x = sine (196.0, fs, 0.2, (size_t) (fs * 5.0));
        const auto t0 = std::chrono::steady_clock::now();
        runChain (empty, x, p);
        const double base = 100.0 * std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count() / 5.0;
        const double off = cpu (false, false), on = cpu (true, false), both = cpu (true, true);
        std::printf ("   CPU de un núcleo: sin pedal %.1f %%, pedal cargado pero apagado %.1f %%, encendido %.1f %%, más captura de ampli %.1f %%\n",
                     base, off, on, both);
        check (off < base + 1.0, "el pedal de captura apagado no gasta CPU");
        check (both < 70.0, "pedal de captura y captura de ampli a la vez corren en tiempo real en esta máquina");
    }

    // Apagado y vuelto a encender en silencio: no suelta la nota anterior
    {
        fx::GuitarChain chain;
        chain.prepare (fs, 64);
        chain.loadPedalCapture (path);
        auto p = cleanParams();
        p.capOn = true;
        auto loud = sine (220.0, fs, 0.3, 48000);
        runChain (chain, loud, p);
        p.capOn = false;
        std::vector<float> off (48000, 0.0f);
        runChain (chain, off, p);
        p.capOn = true;
        std::vector<float> back (48000, 0.0f);
        runChain (chain, back, p);
        double residue = 0.0;
        for (float v : back) residue = std::max (residue, (double) std::abs (v));

        fx::GuitarChain idle;
        idle.prepare (fs, 64);
        idle.loadPedalCapture (path);
        std::vector<float> quiet (48000, 0.0f);
        runChain (idle, quiet, p);
        double floor = 0.0;
        for (size_t i = 24000; i < quiet.size(); ++i) floor = std::max (floor, (double) std::abs (quiet[i]));
        std::printf ("   reencendido en silencio: residuo %.1f dBFS (ruido de reposo de la captura %.1f dBFS)\n", dB (residue), dB (floor));
        check (residue < 1.5 * floor + 1e-4, "al reencender el pedal de captura no suena la nota anterior");
    }
}

//==============================================================================
/** Nivel en dB de un tono (bin exacto) a la salida de la cadena. */
double toneLevel (const fx::ChainParams& p, int bin, double amp = 0.1)
{
    const double fs = 48000.0;
    const int order = 15, n = 1 << order;
    fx::GuitarChain chain;
    chain.prepare (fs, 64);
    auto x = sine (bin * fs / n, fs, amp, (size_t) (2 * n));
    runChain (chain, x, p);
    return 10.0 * std::log10 (std::max (powerSpectrum (x.data() + n, order)[(size_t) bin], 1e-30));
}

void testModulation()
{
    std::printf ("\n11. Wah, octavador, phaser, flanger, tremolo y ecualizador\n");
    const double fs = 48000.0;
    const int order = 15, n = 1 << order;
    auto binOf = [&] (double hz) { return (int) std::lround (hz * n / fs); };

    // Ecualizador: cada banda sube y baja lo que marca su control
    {
        bool ok = true;
        for (int band = 0; band < fx::Equalizer::numBands; ++band)
        {
            const double hz = fx::Equalizer::frequencies[band];
            auto p = cleanParams();
            p.eqOn = true;
            const double flat = toneLevel (p, binOf (hz));
            p.eqBands[band] = 9.0f;
            const double up = toneLevel (p, binOf (hz)) - flat;
            p.eqBands[band] = -9.0f;
            const double down = toneLevel (p, binOf (hz)) - flat;
            std::printf ("   ecualizador, banda de %4.0f Hz: +9 dB -> %+.1f dB, -9 dB -> %+.1f dB\n", hz, up, down);
            ok = ok && std::abs (up - 9.0) < 1.0 && std::abs (down + 9.0) < 1.0;
        }
        check (ok, "ecualizador: cada banda aplica la ganancia pedida (error < 1 dB)");
    }

    // Wah manual: el pico del filtro sigue al control Position
    {
        auto p = cleanParams();
        p.wahOn = true; p.wahMode = 0;
        double best[2] {};
        int i = 0;
        for (float pos : { 0.0f, 1.0f })
        {
            p.wahPosition = pos;
            double top = -300.0;
            for (double hz = 200.0; hz < 4000.0; hz *= 1.12)
            {
                const double level = toneLevel (p, binOf (hz));
                if (level > top) { top = level; best[i] = hz; }
            }
            ++i;
        }
        std::printf ("   wah: pico en %.0f Hz con el pedal atrás y en %.0f Hz con el pedal a fondo\n", best[0], best[1]);
        check (best[0] > 280.0 && best[0] < 450.0 && best[1] > 1800.0 && best[1] < 2700.0, "wah: barre de ~350 Hz a ~2,2 kHz");
    }

    // Octavador: con un La de 220 Hz aparece un La de 110 Hz
    {
        auto p = cleanParams();
        p.octOn = true; p.octSub = 1.0f; p.octDry = 0.0f;
        const int bin = binOf (220.0);
        fx::GuitarChain chain;
        chain.prepare (fs, 64);
        auto x = sine (bin * fs / n, fs, 0.1, (size_t) (2 * n));
        runChain (chain, x, p);
        const auto spec = powerSpectrum (x.data() + n, order);
        auto q = cleanParams();
        const double inputDb = toneLevel (q, bin);
        const double subDb = 10.0 * std::log10 (spec[(size_t) (bin / 2)]), fundDb = 10.0 * std::log10 (std::max (spec[(size_t) bin], 1e-30));
        std::printf ("   octavador: con un La de 220 Hz sale un La de 110 Hz a %+.1f dB respecto a la entrada\n", subDb - inputDb);
        check (bin % 2 == 0 && subDb - fundDb > 10.0 && std::abs (subDb - inputDb) < 12.0, "octavador: genera la octava inferior a un nivel útil");
    }

    // Phaser y flanger: cambian el timbre con el tiempo sin disparar el nivel; tremolo: modula el volumen
    {
        bool ok = true;
        for (int which = 0; which < 3; ++which)
        {
            auto p = cleanParams();
            p.phaserOn = which == 0; p.flangerOn = which == 1; p.tremOn = which == 2;
            p.phaserRate = p.flangerRate = 0.8f; p.tremRate = 0.5f; p.tremDepth = 0.8f;
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            auto x = sine (1000.0, fs, 0.1, 96000);
            runChain (chain, x, p);
            double lo = 1e9, hi = 0.0;
            for (size_t w = 48000; w + 480 <= x.size(); w += 480)
            {
                double peak = 0.0;
                for (size_t k = w; k < w + 480; ++k) peak = std::max (peak, (double) std::abs (x[k]));
                lo = std::min (lo, peak); hi = std::max (hi, peak);
            }
            const char* name = which == 0 ? "phaser" : (which == 1 ? "flanger" : "tremolo");
            std::printf ("   %-8s el nivel de un tono de 1 kHz oscila entre %.1f y %.1f dB\n", name, dB (lo / 0.1), dB (hi / 0.1));
            ok = ok && hi < 0.25 && dB (hi) - dB (lo) > 3.0;
        }
        check (ok, "phaser, flanger y tremolo modulan la señal sin disparar el nivel");
    }

}

//==============================================================================
void testNeural()
{
    std::printf ("\n12. Capturas Neural Amp Modeler\n");
    const double fs = 48000.0;
    const std::string path = std::string (EFFECTSUITE_TEST_DATA) + "/wavenet_a1_standard.nam";

    fx::GuitarChain chain;
    chain.prepare (fs, 64);

    const auto bad = chain.loadNeuralModel (std::string (EFFECTSUITE_TEST_DATA) + "/no_existe.nam");
    check (! bad.ok && ! chain.hasNeuralModel(), "un archivo inexistente se rechaza sin romper nada");

    const auto loaded = chain.loadNeuralModel (path);
    std::printf ("   captura WaveNet estándar: %s%s\n", loaded.ok ? "cargada" : "ERROR: ", loaded.ok ? "" : loaded.error.c_str());
    check (loaded.ok && chain.hasNeuralModel(), "carga una captura WaveNet estándar");
    if (! loaded.ok) return;

    auto p = cleanParams();
    p.ampOn = true;

    // La captura sustituye al ampli modelado: la salida cambia respecto al ampli normal y es finita
    auto x = sine (220.0, fs, 0.2, 96000);
    auto reference = x;
    runChain (chain, x, p);
    {
        fx::GuitarChain modelled;
        modelled.prepare (fs, 64);
        runChain (modelled, reference, p);
    }
    bool finite = true;
    double peak = 0.0, diff = 0.0;
    for (size_t i = 48000; i < x.size(); ++i)
    {
        finite = finite && std::isfinite (x[i]);
        peak = std::max (peak, (double) std::abs (x[i]));
        diff = std::max (diff, (double) std::abs (x[i] - reference[i]));
    }
    std::printf ("   salida con la captura: pico %.1f dBFS\n", dB (peak));
    check (finite && peak > 1e-3 && peak < 4.0 && diff > 1e-3, "la captura procesa la señal en lugar del ampli modelado");

    // Coste: la red neuronal es lo más caro de toda la cadena
    auto y = sine (196.0, fs, 0.2, (size_t) (fs * 10.0));
    const auto t0 = std::chrono::steady_clock::now();
    runChain (chain, y, p);
    const double elapsed = std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count();
    std::printf ("   coste con la captura: %.1f %% de un núcleo (bloques de 64 muestras)\n", 10.0 * elapsed);
    check (elapsed < 5.0, "la captura estándar corre en tiempo real con margen (< 50 % de un núcleo)");

    // A otras frecuencias de muestreo la captura se remuestrea y debe sonar igual que a la suya
    {
        const int order = 15, n = 1 << order;
        double fundamental[3] {}, third[3] {};
        bool resampledFlags[3] {};
        int index = 0;

        for (double rate : { 48000.0, 44100.0, 96000.0 })
        {
            fx::GuitarChain other;
            other.prepare (rate, 64);
            resampledFlags[index] = other.loadNeuralModel (path).resampled;
            const int bin = (int) std::lround (220.0 * n / rate);
            auto tone = sine (bin * rate / n, rate, 0.2, (size_t) (3 * n));
            runChain (other, tone, p);
            const auto spec = powerSpectrum (tone.data() + 2 * n, order);
            fundamental[index] = 10.0 * std::log10 (spec[(size_t) bin]);
            third[index] = 10.0 * std::log10 (spec[(size_t) (3 * bin)]);
            ++index;
        }

        std::printf ("   fundamental y 3.er armónico: 48 kHz %.1f / %.1f dB, 44,1 kHz %.1f / %.1f dB, 96 kHz %.1f / %.1f dB\n",
                     fundamental[0], third[0], fundamental[1], third[1], fundamental[2], third[2]);
        check (! resampledFlags[0] && resampledFlags[1] && resampledFlags[2], "solo se remuestrea cuando el audio va a otra frecuencia que la captura");
        check (std::abs (fundamental[1] - fundamental[0]) < 1.0 && std::abs (fundamental[2] - fundamental[0]) < 1.0
               && std::abs (third[1] - third[0]) < 2.5 && std::abs (third[2] - third[0]) < 2.5,
               "la captura suena igual a 44,1 y 96 kHz que a 48 kHz (nivel y armónicos)");
    }

    // Apagar y reencender el ampli con una captura no hace sonar la última nota
    {
        fx::GuitarChain ghost;
        ghost.prepare (fs, 64);
        ghost.loadNeuralModel (path);
        auto q = p;
        auto loud = sine (220.0, fs, 0.3, 48000);
        runChain (ghost, loud, q);
        q.ampOn = false;
        std::vector<float> off (48000, 0.0f);
        runChain (ghost, off, q);
        q.ampOn = true;
        std::vector<float> back (48000, 0.0f);
        runChain (ghost, back, q);
        double residue = 0.0;
        for (float v : back) residue = std::max (residue, (double) std::abs (v));
        // Referencia: lo que saca la misma captura recién cargada con silencio (su ruido de reposo)
        fx::GuitarChain idle;
        idle.prepare (fs, 64);
        idle.loadNeuralModel (path);
        std::vector<float> quiet (48000, 0.0f);
        runChain (idle, quiet, p);
        double floor = 0.0;
        for (size_t i = 24000; i < quiet.size(); ++i) floor = std::max (floor, (double) std::abs (quiet[i]));

        std::printf ("   ampli con captura apagado y reencendido en silencio: residuo %.1f dBFS (ruido de reposo de la captura: %.1f dBFS)\n",
                     dB (residue), dB (floor));
        check (residue < 1.5 * floor + 1e-4, "al reencender el ampli la captura no suelta la nota anterior (solo su ruido de reposo)");
    }

    // Un archivo con una frecuencia de muestreo disparatada se rechaza en lugar de tumbar la aplicación
    {
        const juce::File original { juce::String (path) };
        const auto broken = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("effectsuite_rate_test.nam");
        auto text = original.loadFileAsString();
        text = text.replaceFirstOccurrenceOf ("{", "{\"sample_rate\": 1000000000.0, ");
        broken.replaceWithText (text);
        fx::GuitarChain guarded;
        guarded.prepare (fs, 64);
        const auto result = guarded.loadNeuralModel (broken.getFullPathName().toStdString());
        check (! result.ok && ! guarded.hasNeuralModel(), "una captura con frecuencia de muestreo absurda se rechaza");
        broken.deleteFile();
    }

    // Al quitarla vuelve el ampli modelado
    chain.clearNeuralModel();
    auto z = sine (220.0, fs, 0.2, 96000);
    runChain (chain, z, p);
    double back = 0.0;
    for (size_t i = 72000; i < z.size(); ++i) back = std::max (back, (double) std::abs (z[i] - reference[i]));
    check (! chain.hasNeuralModel() && back < 1e-3, "al quitar la captura vuelve el ampli modelado");
}

//==============================================================================
/** Ajustes con casi todo encendido, para las pruebas de robustez. */
fx::ChainParams busyParams()
{
    fx::ChainParams p;
    p.gateOn = false; p.compOn = true; p.odOn = true; p.ampOn = true; p.ampModel = 1; p.cabOn = true;
    p.eqOn = true; p.eqBands[2] = 3.0f; p.chorusOn = true; p.delayOn = true; p.reverbOn = true; p.phaserOn = true;
    return p;
}

void testRobustness()
{
    std::printf ("\n13. Robustez (casos encontrados por la revisión independiente)\n");
    const double fs = 48000.0;

    // El resultado no depende del tamaño de bloque
    {
        std::vector<float> reference;
        double worst = 0.0;
        for (int blockSize : { 64, 1, 7, 1024 })
        {
            fx::GuitarChain chain;
            chain.prepare (fs, 1024);
            auto x = sine (196.0, fs, 0.2, 24000);
            runChain (chain, x, busyParams(), blockSize);
            if (reference.empty()) reference = x;
            else for (size_t i = 0; i < x.size(); ++i) worst = std::max (worst, (double) std::abs (x[i] - reference[i]));
        }
        std::printf ("   bloques de 1, 7, 64 y 1024 muestras: diferencia máxima %.2e\n", worst);
        check (worst < 1e-4, "el sonido no depende del tamaño de bloque");
    }

    // Reactivar un bloque no hace sonar restos de la última vez
    {
        bool ok = true;
        double worst = 0.0;
        for (int which = 0; which < 5; ++which)
        {
            auto set = [which] (fx::ChainParams& p, bool on)
            {
                if (which == 0) p.odOn = on; else if (which == 1) p.delayOn = on; else if (which == 2) p.reverbOn = on;
                else if (which == 3) { p.ampOn = on; p.cabOn = on; } else p.fuzzOn = on;
            };
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            auto p = cleanParams();
            set (p, true);
            if (which == 1) p.delayFeedback = 0.8f;
            auto loud = sine (220.0, fs, 0.3, 48000);
            runChain (chain, loud, p);
            set (p, false);
            std::vector<float> silence (4800, 0.0f);
            runChain (chain, silence, p);
            set (p, true);
            std::vector<float> after (48000, 0.0f);
            runChain (chain, after, p);
            double peak = 0.0;
            for (float v : after) peak = std::max (peak, (double) std::abs (v));
            worst = std::max (worst, peak);
            ok = ok && peak < 1e-4;
        }
        std::printf ("   bloque apagado y vuelto a encender en silencio: residuo máximo %.1f dBFS\n", dB (worst));
        check (ok, "al reactivar un bloque no suena nada de la vez anterior");
    }

    // Conmutar bloques y modelos en mitad de una nota no da chasquidos
    {
        struct Switch { const char* name; void (*apply) (fx::ChainParams&); };
        const Switch switches[] {
            { "overdrive on", [] (fx::ChainParams& p) { p.odOn = ! p.odOn; } },
            { "ampli off", [] (fx::ChainParams& p) { p.ampOn = false; } },
            { "pantalla off", [] (fx::ChainParams& p) { p.cabOn = false; } },
            { "modelo de ampli", [] (fx::ChainParams& p) { p.ampModel = 2; } },
            { "modelo de pantalla", [] (fx::ChainParams& p) { p.cabModel = 3; } },
            { "calidad", [] (fx::ChainParams& p) { p.quality = 2; } },
            { "silenciar", [] (fx::ChainParams& p) { p.mute = true; } } };
        double worstRatio = 0.0;
        const char* worstName = "";

        for (auto& sw : switches)
        {
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            fx::ChainParams p;
            p.gateOn = false; p.ampModel = 1;
            auto x = sine (220.0, fs, 0.2, 48000);
            std::vector<float> first (x.begin(), x.begin() + 24000), second (x.begin() + 24000, x.end());
            runChain (chain, first, p);
            double baseline = 0.0;
            for (size_t i = 12001; i < first.size(); ++i) baseline = std::max (baseline, (double) std::abs (first[i] - first[i - 1]));
            const float last = first.back();
            sw.apply (p);
            runChain (chain, second, p);
            double jump = std::abs (second[0] - last);
            for (size_t i = 1; i < 2400; ++i) jump = std::max (jump, (double) std::abs (second[i] - second[i - 1]));
            // Se compara con el mayor salto normal entre muestras, antes y después del cambio
            double after = 0.0;
            for (size_t i = 12001; i < second.size(); ++i) after = std::max (after, (double) std::abs (second[i] - second[i - 1]));
            const double ratio = jump / std::max ({ baseline, after, 1e-6 });
            if (ratio > worstRatio) { worstRatio = ratio; worstName = sw.name; }
        }
        std::printf ("   mayor salto al conmutar: %.2f veces el salto normal de la señal (%s)\n", worstRatio, worstName);
        check (worstRatio < 1.5, "encender, apagar o cambiar de modelo en mitad de una nota no da chasquido");
    }

    // Una muestra no válida no deja la cadena muda
    {
        fx::GuitarChain chain;
        chain.prepare (fs, 64);
        auto p = busyParams();
        p.fuzzOn = true; p.distOn = true; p.wahOn = true; p.octOn = true;
        auto x = sine (220.0, fs, 0.2, 96000);
        x[1000] = std::numeric_limits<float>::quiet_NaN();
        x[2000] = std::numeric_limits<float>::infinity();
        std::vector<float> right;
        runChain (chain, x, p, 64, &right);
        bool finite = true;
        double late = 0.0;
        for (size_t i = 0; i < x.size(); ++i) finite = finite && std::isfinite (x[i]) && std::isfinite (right[i]);
        for (size_t i = 72000; i < x.size(); ++i) late = std::max (late, (double) std::abs (x[i]));
        check (finite && late > 1e-3, "tras un NaN o un infinito a la entrada, la salida sigue siendo válida y vuelve a sonar");
    }

    // Niveles: parecidos entre amplis, nunca por encima de 0 dBFS y sin componente continua
    {
        double maxPeak = 0.0, maxDc = 0.0, spread[2] {};

        for (int engine = 0; engine < 2; ++engine)
        {
        double lo = 1e9, hi = -1e9;
        for (int model = 0; model < fx::voicings::count; ++model)
        {
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            fx::ChainParams p;
            const bool bass = fx::voicings::all[model]->bass;
            p.gateOn = false; p.ampModel = model; p.cabModel = bass ? 3 : 0; p.ampEngine = engine;
            auto x = syntheticRiffForLevels (fs, bass ? 0.5 : 1.0);
            runChain (chain, x, p);
            double sum = 0.0;
            for (float v : x) sum += (double) v * v;
            const double rms = dB (std::sqrt (sum / (double) x.size()));
            lo = std::min (lo, rms); hi = std::max (hi, rms);

            fx::GuitarChain loud;
            loud.prepare (fs, 64);
            p.ampGain = p.ampMaster = p.ampBass = p.ampMid = p.ampTreble = p.ampPresence = 1.0f; p.inputGainDb = 24.0f; p.outputDb = 12.0f;
            auto y = sine (110.0, fs, 1.0, 24000);
            runChain (loud, y, p);
            for (float v : y) maxPeak = std::max (maxPeak, (double) std::abs (v));
        }
        spread[engine] = hi - lo;
        std::printf ("   motor %s: nivel RMS entre los %d amplis con un riff: de %.1f a %.1f dBFS (%.1f dB de diferencia)\n", engine == 0 ? "de circuito" : "clásico", fx::voicings::count, lo, hi, hi - lo);
        }

        for (int which = 0; which < fx::overdrives::count + fx::fuzzes::count; ++which)
        {
            fx::GuitarChain chain;
            chain.prepare (fs, 64);
            auto p = cleanParams();
            const bool od = which < fx::overdrives::count;
            p.odOn = od; p.fuzzOn = ! od; p.odModel = which; p.fuzzModel = which - fx::overdrives::count; p.odDrive = 1.0f; p.fuzzAmount = 1.0f;
            auto x = sine (220.0, fs, 0.3, 96000);
            runChain (chain, x, p);
            double mean = 0.0;
            for (size_t i = 48000; i < x.size(); ++i) mean += x[i];
            maxDc = std::max (maxDc, std::abs (mean / 48000.0));
        }
        std::printf ("   pico con todo al máximo: %.2f dBFS; continua máxima con overdrive o fuzz sin ampli: %.5f\n", dB (maxPeak), maxDc);
        check (spread[0] < 3.0 && spread[1] < 3.0, "los amplis salen a niveles parecidos con los dos motores (menos de 3 dB entre el más flojo y el más fuerte)");
        check (maxPeak <= 1.0, "con todo al máximo la salida no pasa de 0 dBFS");
        check (maxDc < 0.002, "los pedales no dejan componente continua en la salida");
    }

    // Otras frecuencias de muestreo
    {
        bool ok = true;
        for (double rate : { 44100.0, 88200.0, 96000.0, 192000.0 })
        {
            fx::GuitarChain chain;
            chain.prepare (rate, 256);
            auto p = busyParams();
            p.quality = 2;
            auto x = sine (220.0, rate, 0.2, (size_t) rate);
            const auto t0 = std::chrono::steady_clock::now();
            runChain (chain, x, p, 256);
            const double cpu = 100.0 * std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count();
            double peak = 0.0;
            bool finite = true;
            for (size_t i = x.size() / 2; i < x.size(); ++i) { finite = finite && std::isfinite (x[i]); peak = std::max (peak, (double) std::abs (x[i])); }
            std::printf ("   %6.0f Hz, calidad High: pico %.1f dBFS, %.0f %% de un núcleo (sobremuestreo real %dx)\n",
                         rate, dB (peak), cpu, 2 << chain.oversamplerIndex (2));
            ok = ok && finite && peak > 0.01 && cpu < 60.0;
        }
        check (ok, "funciona de 44,1 a 192 kHz sin pasar del 60 % de un núcleo");
    }
}

//==============================================================================
/** Cuerda pulsada sintética (Karplus-Strong) para oír los modelos sin una guitarra real. */
std::vector<float> syntheticRiff (double fs, double transpose)
{
    struct Note { double start, hz; };
    std::vector<Note> notes;
    const double chords[][3] { { 82.41, 123.47, 164.81 }, { 82.41, 123.47, 164.81 }, { 98.0, 146.83, 196.0 },
                               { 110.0, 164.81, 220.0 }, { 82.41, 123.47, 164.81 }, { 73.42, 110.0, 146.83 } };
    double t = 0.1;
    for (auto& c : chords) { for (double hz : c) notes.push_back ({ t, hz }); t += 0.6; }
    for (double hz : { 329.63, 392.0, 440.0, 493.88, 440.0, 392.0, 329.63 }) { notes.push_back ({ t, hz }); t += 0.3; }

    std::vector<float> out ((size_t) (fs * (t + 1.5)), 0.0f);
    std::mt19937 rng (3);
    std::uniform_real_distribution<float> dist (-1.0f, 1.0f);

    for (auto& note : notes)
    {
        const double period = fs / (note.hz * transpose);
        const int len = (int) period;
        const double frac = period - len;
        std::vector<float> line ((size_t) len + 1);
        float lp = 0.0f;
        for (auto& v : line) { lp += 0.35f * (dist (rng) - lp); v = lp; }      // púa: ruido filtrado
        size_t idx = 0;
        float prev = 0.0f;

        for (size_t i = (size_t) (note.start * fs); i < out.size(); ++i)
        {
            const size_t next = (idx + 1) % line.size();
            const float y = (float) ((1.0 - frac) * line[idx] + frac * line[next]);
            out[i] += 0.5f * y;
            line[idx] = 0.997f * 0.5f * (y + prev);
            prev = y;
            idx = next;
        }
    }

    float peak = 0.0f;
    for (float v : out) peak = std::max (peak, std::abs (v));
    for (float& v : out) v *= 0.3f / peak;
    return out;
}

void writeWav (const juce::File& file, const std::vector<float>& left, const std::vector<float>& right, double fs)
{
    file.deleteFile();
    juce::WavAudioFormat format;
    std::unique_ptr<juce::OutputStream> stream = file.createOutputStream();
    if (stream == nullptr) { std::printf ("   no se pudo escribir %s\n", file.getFullPathName().toRawUTF8()); return; }
    auto writer = format.createWriterFor (stream, juce::AudioFormatWriterOptions().withSampleRate (fs).withNumChannels (2).withBitsPerSample (24));
    if (writer == nullptr) return;
    const float* channels[] { left.data(), right.data() };
    writer->writeFromFloatArrays (channels, 2, (int) left.size());
    std::printf ("   escrito %s\n", file.getFullPathName().toRawUTF8());
}

void renderDemos (const juce::File& dir)
{
    std::printf ("\nDemostraciones de audio (guitarra sintética)\n");
    dir.createDirectory();
    const double fs = 48000.0;
    const auto dry = syntheticRiff (fs, 1.0);
    writeWav (dir.getChildFile ("0_entrada_sin_procesar.wav"), dry, dry, fs);

    auto base = [] (int model, float gain) { fx::ChainParams p; p.ampModel = model; p.ampGain = gain; p.quality = 2; return p; };
    struct Demo { const char* file; fx::ChainParams p; };
    std::vector<Demo> demos;
    demos.push_back ({ "1_clean_american.wav", base (0, 0.45f) });
    demos.push_back ({ "2_british_crunch.wav", base (1, 0.6f) });
    { auto p = base (1, 0.6f); p.odOn = true; p.odDrive = 0.6f; demos.push_back ({ "3_british_crunch_con_overdrive.wav", p }); }
    demos.push_back ({ "4_high_gain.wav", base (2, 0.65f) });
    { auto p = base (0, 0.4f); p.compOn = true; p.chorusOn = true; p.reverbOn = true; demos.push_back ({ "5_clean_compresor_chorus_reverb.wav", p }); }
    { auto p = base (0, 0.35f); p.distOn = true; p.distGain = 0.6f; demos.push_back ({ "6_clean_con_distorsion.wav", p }); }
    { auto p = base (0, 0.35f); p.fuzzOn = true; demos.push_back ({ "7_clean_con_fuzz.wav", p }); }
    { auto p = base (2, 0.6f); p.delayOn = true; p.reverbOn = true; p.reverbMix = 0.2f; demos.push_back ({ "8_high_gain_delay_reverb.wav", p }); }

    { auto p = base (0, 0.4f); p.wahOn = true; p.wahMode = 1; p.wahPosition = 0.7f; demos.push_back ({ "13_clean_auto_wah.wav", p }); }
    { auto p = base (0, 0.4f); p.phaserOn = true; demos.push_back ({ "14_clean_phaser.wav", p }); }
    { auto p = base (1, 0.55f); p.flangerOn = true; demos.push_back ({ "15_crunch_flanger.wav", p }); }
    { auto p = base (0, 0.45f); p.tremOn = true; p.reverbOn = true; demos.push_back ({ "16_clean_tremolo_reverb.wav", p }); }

    // Comparación de motores de válvulas: mismo ampli y ajustes, cambia solo el motor
    for (int engine = 0; engine < 2; ++engine)
    {
        static const char* names[2][4] { { "20_circuito_clean_american.wav", "21_circuito_plexi.wav", "22_circuito_british_crunch.wav", "23_circuito_rectified.wav" },
                                         { "20_clasico_clean_american.wav", "21_clasico_plexi.wav", "22_clasico_british_crunch.wav", "23_clasico_rectified.wav" } };
        const int models[4] { 0, 9, 1, 12 };
        const float gains[4] { 0.55f, 0.6f, 0.6f, 0.6f };

        for (int i = 0; i < 4; ++i)
        {
            auto p = base (models[i], gains[i]);
            p.ampEngine = engine;
            demos.push_back ({ names[engine][i], p });
        }
    }

    // Bajo: el mismo riff una octava más grave
    const auto bassDry = syntheticRiff (fs, 0.5);
    auto bassBase = [] (int model, float gain, int cab) { fx::ChainParams p; p.ampModel = model; p.ampGain = gain; p.cabModel = cab; p.quality = 2; return p; };
    demos.push_back ({ "9_bajo_bass_tube.wav", bassBase (6, 0.5f, 3) });
    demos.push_back ({ "10_bajo_bass_clean_compresor.wav", [&] { auto p = bassBase (7, 0.5f, 4); p.compOn = true; return p; }() });
    demos.push_back ({ "11_bajo_bass_rock_bass_drive.wav", [&] { auto p = bassBase (8, 0.5f, 3); p.odOn = true; p.odModel = 3; return p; }() });
    demos.push_back ({ "12_bajo_bass_fuzz.wav", [&] { auto p = bassBase (6, 0.4f, 3); p.fuzzOn = true; p.fuzzModel = 2; return p; }() });

    demos.push_back ({ "17_bajo_octavador.wav", [&] { auto p = bassBase (6, 0.45f, 3); p.octOn = true; return p; }() });

    for (auto& d : demos)
    {
        fx::GuitarChain chain;
        chain.prepare (fs, 64);
        auto left = juce::String (d.file).contains ("bajo") ? bassDry : dry;
        std::vector<float> right;
        runChain (chain, left, d.p, 64, &right);
        writeWav (dir.getChildFile (d.file), left, right, fs);
    }
}
}

int main (int argc, char** argv)
{
    juce::ScopedNoDenormals noDenormals;
    std::printf ("EffectSuite: medidas del motor de audio\n");

    testToneStack();
    testOverdrive();
    testAliasing();
    testLatency();
    testCpu();
    testTuner();
    testGate();
    testLevels();
    testStability();
    testPedals();
    testModulation();
    testNeural();
    testRobustness();
    testSecondBatch();
    testBassPreamp();
    testCleanBlend();
    testCapturePedal();

    if (argc == 3 && juce::String (argv[1]) == "--render")
        renderDemos (juce::File::getCurrentWorkingDirectory().getChildFile (juce::String (argv[2])));

    std::printf ("\n%s\n", failures == 0 ? "TODAS LAS PRUEBAS PASAN" : "HAY PRUEBAS QUE FALLAN");
    return failures == 0 ? 0 : 1;
}
