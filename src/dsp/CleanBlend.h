#pragma once
#include <cmath>
#include "OnePole.h"
#include "TimeEffects.h"

namespace fx
{
/** Filtro de segundo orden paso bajo o paso alto (Butterworth). Dos en cascada dan un Linkwitz-Riley de 4.º orden. */
struct Butterworth2
{
    void set (bool highPass, double hz, double sampleRate) noexcept
    {
        const double w = 2.0 * 3.14159265358979323846 * hz / sampleRate;
        const double alpha = std::sin (w) / (2.0 * 0.7071067811865476), c = std::cos (w), a0 = 1.0 + alpha;
        b0 = (highPass ? (1.0 + c) : (1.0 - c)) * 0.5 / a0;
        b1 = (highPass ? -(1.0 + c) : (1.0 - c)) / a0;
        b2 = b0;
        a1 = -2.0 * c / a0;
        a2 = (1.0 - alpha) / a0;
    }

    void reset() noexcept { s1 = s2 = 0.0; }

    inline double process (double x) noexcept
    {
        const double y = b0 * x + s1;
        s1 = b1 * x - a1 * y + s2;
        s2 = b2 * x - a2 * y;
        return y;
    }

    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0, s1 = 0.0, s2 = 0.0;
};

/** Mezcla en paralelo de la señal limpia con la salida del ampli y la pantalla.

    Técnica habitual en el bajo: los graves salen limpios y la distorsión solo aporta medios y agudos.
    Por debajo de la frecuencia de cruce suena la señal limpia y por encima la del ampli, separadas con un
    cruce Linkwitz-Riley de 4.º orden, cuyas dos mitades suman plano. Blend pasa de solo ampli (0) al
    cruce completo (1).

    La señal limpia se retrasa lo mismo que tarda la del ampli (sobremuestreo y, si la hay, conversión de
    frecuencia de la captura), para que en el cruce no se cancelen. Los filtros del ampli y de la pantalla
    también giran la fase de los graves; si alguna combinación suena hueca, el inversor de fase lo corrige.
*/
class CleanBlend
{
public:
    void prepare (double sampleRate, int maxBlockSize)
    {
        fs = sampleRate;
        line.prepare (maxBlockSize + 128);      // un bloque entero más el retraso del ampli
        blend.prepare (fs, 30.0);
        cleanGain.prepare (fs, 30.0);
        crossover = -1.0;
        reset();
    }

    void reset() noexcept
    {
        line.reset();
        for (auto& f : lowPass)  f.reset();
        for (auto& f : highPass) f.reset();
        blend.snap (blend.target);
        cleanGain.snap (cleanGain.target);
    }

    /** blendPos de 0 a 1; crossoverHz de 80 a 250; cleanDb, nivel de la señal limpia; invert, polaridad de la limpia. */
    void setControls (double blendPos, double crossoverHz, double cleanDb, bool invert) noexcept
    {
        blend.target = blendPos;
        // La señal limpia entra mucho más baja que la que sale del ampli: +9 dB la ponen a la par
        cleanGain.target = (invert ? -1.0 : 1.0) * std::pow (10.0, (cleanDb + 9.0) / 20.0);

        if (crossoverHz != crossover)
        {
            crossover = crossoverHz;
            for (auto& f : lowPass)  f.set (false, crossover, fs);
            for (auto& f : highPass) f.set (true, crossover, fs);
        }
    }

    bool active() const noexcept { return blend.target > 0.0 || blend.current > 1e-6; }

    /** Escribe en la entrada limpia cada muestra; hay que llamarlo siempre, para que el retardo tenga historia. */
    inline void pushClean (float x) noexcept { line.write (x); }

    /** wet es la salida del ampli y la pantalla en la muestra que corresponde a la limpia escrita hace
        "back" muestras (las del bloque que aún quedan por delante). latency, retraso del camino del ampli. */
    inline float process (float wet, int back, double latency) noexcept
    {
        const double clean = line.read (1.0 + back + latency);
        double low = clean, high = wet;
        for (auto& f : lowPass)  low = f.process (low);
        for (auto& f : highPass) high = f.process (high);

        const double b = blend.next();
        const double split = high + cleanGain.next() * low;
        return (float) (wet + b * (split - wet));
    }

private:
    double fs = 48000.0, crossover = -1.0;
    DelayLine line;
    Butterworth2 lowPass[2], highPass[2];
    Smoothed blend, cleanGain;
};
}
