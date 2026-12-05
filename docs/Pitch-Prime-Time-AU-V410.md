# Pitch Effects и Prime Time III в AU 1.11.0

Локальная universal-сборка arm64 и x86_64 содержит 135 заводских программ 4.10. Шесть Pitch Effects добавлены в банк 8 с позициями 8.1–8.6. Старые позиции Program и ID параметров сохранены. [AU 1.11.0](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.11.0/Lexicon480LProbe.component) · [Каталог](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.11.0/catalog.json) · [Проверка 135 программ](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.11.0/builtin-au-audit.json)

## Pitch Effects

В редакторе доступны 17 штатных параметров, четыре страницы LARC и кнопка SNC. Изменяемый фейдер проходит через штатный обработчик 68008. Записи в окно DMA доходят до памяти Z80. Штатный Play Sync передаёт обоим Z80 команду `0x29`. У всех шести пресетов она меняет PCM, сохраняя значения всех 17 фейдеров. При переключении Stereo и Dual Mono испытана последовательность MOD → SNC → правка соответствующего канала. REF и MIR хранят штатные слова. Ввод MIDI Note Event в этом AU ещё не подключён. [Проверка AU](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.11.0/pitch-au-audit.json) · [Проверка редактора](../analysis/local/pitch-au-v410/juce-audit.log)

Форматтер V4.10 показывает `+10C/−10C` у 8.3. Фактический шаг DSP `±3/256` даёт около 1011,72/988,36 Гц от 1000 Гц. Дисплей получает рассчитанный 68008 шаг из рендера. В серии 8.3 проверены независимая Fine L, Glide L, правка Pre-Delay после Glide и возвращение к независимым каналам через Dual Mono и Fine R. Рендеры 128/256 побайтно совпали при 48 кГц. Серия 8.3 побайтно совпала на Rosetta x86_64. [Расчёт и отдельный прогон 68008](../analysis/local/pitch-au-v410/calibration/README.md) · [WAV из внутреннего AU-хоста](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.11.0/pitch-8.3-edit-series.wav)

## Prime Time III

С установленной 1.10.1 совпадает бинарник исходного стенда. В восьми пресетах серии правок заканчивались ошибкой `−10863`. Трасса Z80 указывает на `CP n` в `0x0d9f`. Прошивка изменила операнд с `F5` на `F3`, а в исходной сборке отсутствовал нужный вариант перевода. Для обоих Z80 при сборке экспортируются варианты восьми инструкций `CP n` и `LD r,n`, в операнды которых пишет код модуляции Prime Time III. [Исходный воспроизводитель](../analysis/local/prime-time-edits-v410/reproduce.py) · [Трасса остановки](../analysis/local/prime-time-edits-v410/diagnose-code.log) · [Экспорт перевода](../tools/ReadPrimeTimeZ80.java)

Десять пресетов прошли по четыре серии правок при 48 кГц, отдельно на 128 и 256 кадрах. Проверены Dry/Wet, все 18 параметров, быстрые изменения Dry/Wet и чередование Mix с другими правками. Все 80 прогонов вернули каждый запрошенный кадр. Каждая пара 128/256 побайтно совпала, включая участок после возврата фейдеров. В двух равномерных прогонах 15.1 на 128 кадрах хост получил все блоки, два из 6000 завершились позже дедлайна 2,667 мс. Максимум от запланированного начала составил 2,759 мс. На крайних значениях нескольких петель feedback в четырёх пресетах наблюдалось насыщение постоянной составляющей. При возврате фейдеров звук восстанавливался на том же экземпляре. [Сравнение до и после](../analysis/local/prime-time-edits-v410/summary.json) · [128 кадров](../analysis/local/prime-time-edits-v410/candidate-128/results.json) · [256 кадров](../analysis/local/prime-time-edits-v410/candidate-256/results.json)

## Повтор проверки

```sh
python3 -B -m tools.build_factory_reverbs
python3 -B -m tools.verify_builtin_au
python3 -B -m tools.verify_pitch_au --intel
python3 -B -m tools.verify_random_hall_infinite
```

Для серии Prime Time используется `analysis/local/prime-time-edits-v410/reproduce.py` с `--out` на каталог сборки и `--stress`. Установленная 1.10.1 проверена отдельно от локального кандидата.
