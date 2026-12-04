#pragma once
#include "OnePole.h"
#include "Saturator.h"

namespace fx
{
/** Previo de bajo en formato pedal: saturación, mezcla con la señal limpia y ecualizador de tres bandas.

    Dos modos:
    - Cálido (estilo previo de válvulas con caja directa): satura toda la señal de forma suave y
      asimétrica, y recorta agudos como lo haría un altavoz de bajo.
    - Moderno (estilo distorsión de bajo actual): quita los graves antes de saturar, recorta más
      duro en dos etapas y deja más agudos y "gruñido" en medios altos. Los graves vuelven por Blend.

    Blend mezcla la señal saturada con la limpia. Bass, Mid y Treble van de -12 a +12 dB; Mid tiene
    la frecuencia ajustable entre 250 Hz y 3 kHz. Se procesa sobremuestreado, como los demás pedales
    de antes del ampli.
*/
class BassPreamp
{
public:
    static constexpr int numModels = 2;

    void prepare (double sampleRate) noexcept
    {
        fs = sampleRate;
        dcBlock.setCutoff (10.0, fs);
        level.prepare (fs);
        blend.prepare (fs);
        drive.prepare (fs);
        applyModel();
        reset();
    }

    void reset() noexcept
    {
        preHp.reset(); preHp2.reset(); postLp.reset(); dcBlock.reset();
        first.reset(); second.reset();
        bass.reset(); mid.reset(); treble.reset(); grunt.reset();
        level.snap (level.target);
        blend.snap (blend.target);
        drive.snap (drive.target);
    }

    /** model: 0 = Cálido, 1 = Moderno. Los demás controles de 0 a 1, salvo las bandas, en dB. */
    void setControls (int model, double drivePos, double blendPos, double bassDb, double midDb,
                      double midFreqPos, double trebleDb, double levelPos) noexcept
    {
        model = model <= 0 ? 0 : 1;

        if (model != mode)
        {
            mode = model;
            applyModel();
            reset();
        }

        drive.target = (mode == 0 ? 2.0 * std::pow (30.0, drivePos) : 3.0 * std::pow (60.0, drivePos));
        blend.target = blendPos;
        level.target = 2.0 * levelPos * levelPos;

        const double freq = 250.0 * std::pow (12.0, midFreqPos);
        if (bassDb != lastBass || midDb != lastMid || freq != lastFreq || trebleDb != lastTreble)
        {
            lastBass = bassDb; lastMid = midDb; lastFreq = freq; lastTreble = trebleDb;
            bass.setShelf (false, mode == 0 ? 80.0 : 100.0, bassDb, fs);
            mid.set (freq, 0.9, midDb, fs);
            treble.setShelf (true, mode == 0 ? 3000.0 : 4500.0, trebleDb, fs);
        }
    }

    inline double process (double x) noexcept
    {
        const double g = drive.next();
        double wet;

        if (mode == 0)
        {
            // Una etapa suave y asimétrica sobre toda la señal (armónicos pares, como una válvula)
            wet = first.process (g * preHp.hp (x), 0.35, tanhWarm) / (0.6 + 0.4 * std::sqrt (g));
            wet = postLp.lp (wet);
        }
        else
        {
            // Sin graves antes de saturar: así no se embarran. Dos etapas, más duras
            const double y = first.process (g * preHp2.hp (preHp.hp (x)), 0.1, tanhModern1);     // 12 dB/oct
            wet = second.process (2.5 * y, -0.1, tanhModern2) * 0.55;
            wet = grunt.process (postLp.lp (wet));
        }

        const double b = blend.next();
        double y = b * dcBlock.hp (wet) + (1.0 - b) * x;
        y = treble.process (mid.process (bass.process (y)));
        return y * level.next();
    }

private:
    void applyModel() noexcept
    {
        preHp.setCutoff (mode == 0 ? 35.0 : 250.0, fs);
        preHp2.setCutoff (250.0, fs);
        postLp.setCutoff (mode == 0 ? 4500.0 : 7500.0, fs);
        grunt.set (1600.0, 1.1, 5.0, fs);       // "gruñido" en medios altos del modo moderno
        lastBass = lastMid = lastFreq = lastTreble = -1000.0;
    }

    double fs = 48000.0;
    int mode = -1;
    double lastBass = -1000.0, lastMid = -1000.0, lastFreq = -1000.0, lastTreble = -1000.0;
    const double tanhWarm = std::tanh (0.35), tanhModern1 = std::tanh (0.1), tanhModern2 = std::tanh (-0.1);
    OnePole preHp, preHp2, postLp, dcBlock;
    Saturator first, second;
    PeakFilter bass, mid, treble, grunt;
    Smoothed level, blend, drive;
};
}
