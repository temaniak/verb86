# Заводские ревербераторы 480L в локальном AU

## Понижение Bass Multiply в Random Hall, версия 1.6.1

На 11.1 Large RHall правка ×1,2 → ×0,2 останавливала AU 1.6.0 на блоке с кадра 23 040. Поток Z80 записал `0xEF` инструкцией `0x049C` в слово WCS 77 второго HSP. В упаковке `0x0487–0x049C` старшие разряды модуля успели округлиться к нулю, а бит знака оставался выставлен. Декодер отвергал эту комбинацию. Сборка 1.6.1 исполняет её как нулевой вклад умножения с обычным тактированием и штатным флагом накопления. PCM и записи WCS до прежней остановки совпали при 128 и 256 кадрах, а полные исправленные записи совпали между этими размерами блока. [Исходная упаковка Z80](../analysis/local/eq-v410/z80-coefficients.txt) · [Распиновка арифметики HSP, § 4.2.8](https://www.opweb.de/pdf/lexicon--480l--service--ID9532.pdf#page=32) · [Повтор исходных остановок на пяти правках](../analysis/local/controller-aot-v410/factory-reverbs-v410/rhall-bass-fix/native-replay.json)

Во внутреннем AU при 48 кГц / 256 сделано 480 живых правок на всех 24 патчах Random Hall. При первом понижении продолжался текущий хвост. Отдельные удары после понижения и после прохода всей шкалы дали новый стереохвост в том же экземпляре. Первые две секунды заводского PCM всех 75 программ побайтно совпали с 1.6.0, как и четыре прежних контрольных записи Hall и Double Delay. При равномерном рендере со сменой Bass Multiply, Size и Program все 3000 блоков уложились в 5,333 мс. Системная версия при проверке была 1.6.0. [Локальный AU 1.6.1](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.1/Lexicon480LProbe.component) · [Прогон Bass Multiply](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.1/extended-bass-cycle.json) · [Сводка и хеш](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.1/verification.json) · [Large RHall, WAV](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.1/audition/11.1-bass-cycle.wav)

## Random Hall и Ambience в версии 1.6.0

В локальной сборке **1.6.0 (15)** меню **Program** содержит 75 позиций. Добавлены 24 заводских патча Random Hall (`0x67`) и 13 патчей Ambience (`0x68`). Random Hall занимает позиции 38–61, Ambience — 62–74. Имена, номера и слова заводских параметров берутся из ROM 4.10. В позиции 74 находится 14.7 Warehouse. [Локальная сборка](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/Lexicon480LProbe.component) · [Список Program](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/program-menu.tsv)

AU показывает 24 фейдера Random Hall и 10 Ambience, включая Size. Шкалы и зависимые от Size значения индикации получены исполнением функций LARC. У Warehouse штатный Spin хранится словом 56, а дисплей показывает 48. AU хранит заводской вариант отдельным положением с тем же показанием. Смена Spin и возврат в заводское положение проверены по PCM. [Раскладка Random Hall](../analysis/local/controller-aot-v410/factory-reverbs-v410/random-ambience-probes/larc-11.1/layout-103.tsv) · [Раскладка Ambience](../analysis/local/controller-aot-v410/factory-reverbs-v410/random-ambience-probes/larc-13.1/layout-104.tsv) · [Раскладка Warehouse](../analysis/local/controller-aot-v410/factory-reverbs-v410/random-ambience-probes/larc-13.1/warehouse-layout/layout-104.tsv)

При сбросе Random Hall исходный контроллер закрывает задачи `0x2c`/`0x2d` через `TRAP #0`, сервис `1`. Для конечного RT эти задачи отсутствуют. Такой вызов вернул статус `1` в двух прогонах оригинального ядра со штатным загрузчиком, планировщиком и зарегистрированным драйвером. Потоковый контроллер воспроизводит эту ветку строго для вызова из загрузчика Random Hall. Для Ambience в живом пути доступен исходный обработчик команды HSP `0x2f`. [Путь контроллера](../native/live_controller.cpp) · [Контроль ядра для 0x2c](../analysis/local/controller-aot-v410/factory-reverbs-v410/random-ambience-probes/kernel-2c.json) · [Контроль ядра для 0x2d](../analysis/local/controller-aot-v410/factory-reverbs-v410/random-ambience-probes/kernel-2d.json)

### Заводской звук и смена программы

Заводской PCM всех 37 патчей побайтно совпал с прямым исполнением исходных снимков 68008 и двух Z80. Проверочные записи содержат от 10 до 66 секунд. Повторный выбор каждого патча через заводское меню воспроизвёл те же первые две секунды и те же настройки ручек. Все 38 прежних позиций Program совпали с координатами и PCM версии 1.5.2 в одинаковом входном тесте. [Заводские сравнения](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/extended-factory.json) · [Сравнение с 1.5.2](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/previous-1.5.2-pcm.json) · [Сценарий проверки](../tools/verify_extended_reverbs.py)

У всех 37 записей переменная составляющая хвоста затухает. Самый длинный заводской патч 14.0 Reverb Tail в последнюю секунду 66-секундного рендера оставляет около −71 дБFS переменной составляющей и постоянное смещение −729/−611 отсчётов. Такой же остаток есть в исходном PCM со стенда. [Рендер Reverb Tail](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/audition/14.0-factory.wav)

### Смена Size

У всех 37 патчей выполнено по три смены Size на одном экземпляре. Каждый цикл проходил крайние положения и возвращался к заводскому размеру. Отдельный удар примерно через 1,09 с после каждой смены дал новый стереохвост во всех 111 переходах. В парных записях с тишиной вместо нового удара во всех последних контрольных окнах получен цифровой ноль. Всего проверены 34 живых фейдера, включая оба Size. [Переходы Size и измерения](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/extended-size.json) · [Остальные фейдеры](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/extended-controls.json)

### Максимальный RT и нагрузка

После окончания входного сигнала при максимальном Size и слове RT 63 уровень в полосе 707–1414 Гц у Large RHall составил −51,7 дБFS в окне 8–9 с и −74,3 дБFS в окне 20–21 с. У Very Large Ambience получены −59,4 и −81,1 дБFS. Показания LARC в этой пробе составили 63,75 с и 65,39 с соответственно. [Измерения](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/extended-long.json) · [Large RHall, WAV](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/audition/11.1-long-rt.wav) · [Very Large Ambience, WAV](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/audition/13.1-long-rt.wav)

Три равномерных прогона при 48 кГц / 256 включали по 12 операций Program, Size и RT Mid. Из 3000 блоков все закончились до дедлайна 5,333 мс. Максимум CPU составил 1,490 мс, максимум от планового начала — 1,494 мс. [Три прогона](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/extended-clock.json) · [Сводка и хеш AU](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/verification.json)

### Границы проверки

Открытый режим Random Hall `Infinite` требует запуска и остановки задачи 68008, которая выдерживает задержки по тикам ядра и обновляет HSP. В AU доступны 64 конечных положения RT Mid. Все 24 заводские программы Random Hall используют конечные положения. Сравнение звука текущей сборки проведено на внутреннем AU-хосте и прямом исполнении снимков ROM на программной плате.

### Установленный AU

Системный Core Audio находит одну регистрацию 1.6.0 (15). В отдельном хосте сверены названия, позиции и заводские номера всех 75 пунктов Program. Стандартное окно AUGenericView показало все 75 пунктов и выбрало Large RHall, Very Large Ambience и Warehouse по их заводским номерам. Прежняя системная 1.5.1 сохранена вне папок сканирования. [Проверка установленных версий](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/installed-audit/verification.json) · [Резервная 1.5.1](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.6.0/rollback-1.5.1/Lexicon480LProbe.component)

## Полный набор патчей дескриптора 0x06 в версии 1.5.2

В локальной сборке **1.5.2 (14)** в меню **Program** доступны 38 пунктов. Это 21 патч семейства Large Hall, все 16 патчей на дескрипторе Music Club и A Plate и Double Delay. Новые позиции занимают индексы 24–37. Сравнение с 1.5.1 подтвердило соответствие первых 24 индексов прежним заводским номерам. В стандартном окне AUGenericView выбор 4.5 Fat Plate дал Program 37 и заводской номер 35. Все 38 позиций прошли сравнение PCM при выборе через Program. [Локальная сборка](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.2/Lexicon480LProbe.component) · [Список Program](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.2/program-menu.tsv) · [Проверка выбора](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.2/program-selector/matches.json)

### Затухание

Во внутреннем хосте при 48 кГц / 256 все 14 новых патчей дали разные стереоотклики. Первые десять секунд каждого заводского отклика совпали побайтно с прямым рендером из снимка исходной прошивки. Повторный выбор патча вернул тот же PCM. Максимальный уровень переменной составляющей в последнюю секунду заводского рендера составил −99,6 дБFS. [Заводские рендеры и измерения](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.2/stock.json)

Заводской RT60 оценён по участку спада T20 в полосе 707–1414 Гц. Для максимального RT Mid при Size 38 м оценка сделана по спаду на участке 2–15 с после окончания сигнала с остальными ручками в заводских положениях. На восьмой секунде во всех 14 записях оставался хвост. [Замеры максимального RT Mid](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.2/long.json)

| Новый патч | Заводское показание RT Mid, с | Заводской RT60 в полосе 1 кГц, с | RT60 при максимальном RT Mid и 38 м, с |
|---|---:|---:|---:|
| 2.2 Large Room | 0,70 | 0,74 | 17,91 |
| 2.3 Medium Room | 0,50 | 0,53 | 17,83 |
| 2.6 LG Wood Room | 1,33 | 1,14 | 21,49 |
| 2.7 SM Wood Room | 0,71 | 0,61 | 21,47 |
| 2.8 Large Chamb. | 0,88 | 0,95 | 35,65 |
| 3.2 Buckram | 0,24 | 0,51 | 57,22 |
| 3.7 Silica Beads | 5,46 | 1,56 | 13,14 |
| 3.8 Inside Out | 1,36 | 1,36 | 20,80 |
| 3.9 Ricochet | 1,56 | 0,91 | 32,70 |
| 3.0 Varoom | 0,78 | 1,05 | 48,25 |
| 4.2 Snare Plate | 1,84 | 1,87 | 47,65 |
| 4.3 Small Plate | 1,65 | 1,70 | 42,74 |
| 4.4 Thin Plate | 1,59 | 1,44 | 48,91 |
| 4.5 Fat Plate | 1,98 | 2,13 | 59,21 |


В verb86 для банка Plate (4.1–4.5) внутренняя позиция MIX `ALL EFFECTS` передаётся контроллеру как 255. У заводского значения 254 та же надпись, но оно оставляет короткую сухую атаку перед Pre-Delay. Сохранённое значение, промежуточный MIX, внешний Dry/Wet и DSP не меняются. Тест `tools/verify_plate_mix_au.py` сравнивает заводской MIX с истинным wet-режимом на 44,1, 48 и 96 кГц, включая контроль неизменности хвоста, промежуточного MIX и программы вне банка.

У Silica Beads заводской Bass Multiply ×0,2 и Crossover 4,395 кГц значительно укорачивают спад в полосе 1 кГц. В отдельном прогоне с Bass Multiply ×1,0 в той же полосе измерено 5,43 с. [Сравнение Silica Beads](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.2/silica-bass-check/comparison.json) · [Заводской Fat Plate, WAV](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.2/audits/4.5/factory.wav)

### Смена Size

На каждом патче во время звучания Size прошёл от заводского положения через 38 м и 4 м обратно к исходному. Через секунду после каждого из 42 переходов подавался новый удар. Контрольная запись проходила ту же последовательность с тишиной вместо нового удара. После каждого перехода новый удар дал стереохвост. В обоих вариантах в последнем контрольном окне каждого размера переменная составляющая не превышала −97,8 дБFS, а постоянная составляющая по модулю была меньше 18 отсчётов при полном масштабе 131 072. [Все 42 перехода и контрольные пары](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.2/size.json)

### Исправление Buckram и регрессия

При максимальном RT Mid у Buckram команда 68008 `DIVU.W (A0),D1` получала частное 65 536. Прежняя трансляция SLEIGH теряла переполнение, поэтому штатная арифметика доходила до исключения CHK и AU останавливал рендер. Эмулятор теперь выставляет V и сохраняет регистр результата для этой формы DIVU. Исходная прошивка сама выполняет ветку обработки переполнения. Проверены пошаговый и пакетный пути CPU. Заводской PCM всех 14 патчей, 28 записей проверки Size и 13 ранее завершавшихся длинных рендеров совпали с PCM до исправления. Также совпали четыре эталона Large Hall и Double Delay. [Инструкции CPU](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.2/buckram-diagnostics/divu-check.txt) · [Регрессия PCM и хеш бинаря](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.2/verification.json) · [Buckram при максимальном RT Mid, WAV](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.2/audits/3.2/long/max-rt-mid.wav)

## Выбор патча в Program, версия 1.5.1

В системную папку Components установлена 1.5.1, сборка 13. Первый параметр **Program** показывает 24 заводских патча, включая Double Delay. Координаты 0 и 1 сохранены за Large Hall и Double Delay. В версии 1.5.0 этот параметр показывал два пункта. Заводское меню AU отдельно содержало все 24.

В новом процессе стандартное окно macOS AUGenericView показало все 24 пункта установленной 1.5.1. Выбор **4.1 A PLATE** через сам выпадающий список дал значение Program 23 и заводской номер 31 из ROM. На внутреннем хосте все 24 выбора через Program дали те же PCM, что и загрузка соответствующих заводских состояний в 1.5.0. Отдельно проверена смена по автоматизации с последующим изменением Pre-Delay. В трёх прогонах при 48 кГц / 256, включая 30 переключений, все 3000 блоков уложились в 5,333 мс. [Список Program](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.1/program-menu.tsv) · [Сравнения PCM](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.1/program-selector/matches.json) · [Тайминг](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.1/program-clock.json) · [Резервная 1.5.0](../analysis/local/controller-aot-v410/factory-reverbs-v410/program-1.5.1/rollback-1.5.0/Lexicon480LProbe.component)

## Состав и проверки версии 1.5.0

В меню Factory Presets включены все 21 заводская программа прошивки 4.10 с дескриптором Large Hall `0x02`. Второй дескриптор `0x06` представлен двумя программами, 2.1 Music Club и 4.1 A Plate. В этом же AU доступен прежний 6.2 Double Delay. Сборка 12 использует локальные подготовленные состояния на этом Mac. [Кандидат AU](../analysis/local/controller-aot-v410/factory-reverbs-v410/final/Lexicon480LProbe.component) · [Номера слотов, параметры ROM и пути к снимкам](../analysis/local/controller-aot-v410/factory-reverbs-v410/final/catalog.json)

## Заводские программы и штатные ручки

| Дескриптор | Заводские слоты в этой сборке | Ручки LARC |
|---|---|---|
| `0x02` | Весь банк 1, затем 2.4, 2.5, 2.9, 2.0, 3.1, 3.3–3.6, 14.2 и 14.3 | 24, включая шесть ранних отражений |
| `0x06` | 2.1 Music Club, 4.1 A Plate | 16, включая два ранних отражения |

У каждого патча сборщик сверяет исходную запись ROM с записью активной программы и со всеми словами параметров в банке A процессора 68008. Рендер использует оба Z80 и исходный микрокод HSP выбранного патча. При выборе AU готовит полный экземпляр на потоке вызова свойства PresentPreset. На границе аудиоблока рендер принимает готовый экземпляр. Предыдущий хвост при этом обрывается. Освобождение прежнего экземпляра происходит вне рендера. [Сборщик](../tools/build_factory_reverbs.py) · [Смена подготовленного состояния](../native/factory_reverbs.hpp)

Для `0x06` функции индикации 68008 проверены отдельно. Индексы, диапазоны, форматирование и обработчики шестнадцати доступных ручек соответствуют общей раскладке. Проверены все 20 480 комбинаций положения RT Mid или Spread, Size и группы Decay Optimization. AU обновляет список доступных ручек при смене патча. [Страницы LARC Music Club](../analysis/local/controller-aot-v410/factory-reverbs-v410/larc-06/layout-6.tsv) · [Показания по Size и DCO](../analysis/local/controller-aot-v410/factory-reverbs-v410/larc-06/hall-dependent.tsv)

## Заводской звук и повторный выбор

Стерео, 48 кГц, блок 256. Каждый патч получил один и тот же 128-миллисекундный сигнал. После выбора другого патча, подачи сигнала и возврата в исходный патч первые десять секунд PCM совпали побайтно с его первым рендером. Тот же десятисекундный участок отдельно воспроизведён напрямую из исходных снимков 68008 и обоих Z80 на том же программном HSP. У 23 реверберационных программ получены 23 разных PCM. До нового удара возвращённый патч выдавал цифровой ноль. [Сравнения и хеши](../analysis/local/controller-aot-v410/factory-reverbs-v410/final/stock.json) · [Сценарий проверки](../tools/verify_factory_reverbs.py)

| Программа | RT Mid на LARC, с | Оценка RT60 по спаду T20 в полосе 707–1414 Гц, с |
|---|---:|---:|
| 1.1 Large Hall | 2,19 | 2,27 |
| 1.7 Large Church | 4,04 | 4,46 |
| 1.0 Auto Park | 5,29 | 5,21 |
| 2.4 Small Room | 0,31 | 0,32 |
| 2.1 Music Club | 1,03 | 0,97 |
| 4.1 A Plate | 2,00 | 1,75 |

В таблице приведена оценка по участку спада от −5 до −25 дБ. Для короткого 2.5 Very Small измерение не дало устойчивого T20. Его стереоотклик прошёл сравнение с прямым рендером. WAV содержат заводской уровень без нормализации, 24-битный стерео PCM. [Large Church](../analysis/local/controller-aot-v410/factory-reverbs-v410/final/audits/1.7/factory.wav) · [Music Club](../analysis/local/controller-aot-v410/factory-reverbs-v410/final/audits/2.1/factory.wav) · [A Plate](../analysis/local/controller-aot-v410/factory-reverbs-v410/final/audits/4.1/factory.wav)

## Size во время звучания

На каждом из 23 патчей сигнал продолжал играть во время движения Size. После возврата к заводскому размеру сделаны парные прогоны с новым ударом и с тишиной. Выходы до нового удара совпали, после него в обоих каналах каждого патча появился новый хвост. В контрольном окне перед ударом худший уровень переменной составляющей составил −101,3 дБFS, наибольшая абсолютная постоянная составляющая — 13,41 кода при полном масштабе 131 072. [Все пары по патчам](../analysis/local/controller-aot-v410/factory-reverbs-v410/final/size.json)

## Длинный RT Mid

При 38 м и максимальном слове RT Mid на `0x06` отдельный удар всё ещё давал на восьмой секунде −63,8 дБFS у Music Club и −47,0 дБFS у A Plate в полосе 707–1414 Гц. Наклон на участке 2–15 с дал оценки RT60 17,7 и 41,3 с с заводскими фильтрами и остальными параметрами соответствующего патча. AU сообщает хосту время обработки хвоста с учётом RT Mid, Size, DCO и Bass Multiply. [Измерения длинного хвоста](../analysis/local/controller-aot-v410/factory-reverbs-v410/final/long.json)

## Регрессия и границы проверки

У Large Hall побайтно проверены заводской звук, движение Size на играющем входе и длинная запись при максимальном RT. У Double Delay проверен заводской PCM. Во внутреннем хосте также проверены загрузка патча до и после Initialize, повторная инициализация с сохранением значения ручки и быстрый повторный выбор патча. Формат сохранения всей сессии AU через ClassInfo остаётся отдельной задачей. [Сравнения с эталонами 1.4.2](../analysis/local/controller-aot-v410/factory-reverbs-v410/final/baseline/comparison.json) · [Проверка состояния экземпляра](../analysis/local/controller-aot-v410/factory-reverbs-v410/final/lifecycle/state.json)

Три прогона по 1000 блоков на равномерном расписании включали по десять смен заводского патча из параллельного потока управления. От планового начала блока до конца обработки p99 составил 0,899–0,910 мс, максимум 1,855 мс. Все 3000 блоков уложились в 5,333 мс. [Тайминг итоговой сборки](../analysis/local/controller-aot-v410/factory-reverbs-v410/final/clock.json)

Аудиопроверка выполнена через AUv2 во внутреннем хосте. Сопоставление с записью физического 480L и прослушивание этой сборки в Logic остаются открытыми. Физическая фаза счётчика DAM и фронт BUSACK на аппаратной плате сохраняют прежнюю неопределённость.
