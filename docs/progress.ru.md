![Monarch Project: самурай в шлеме с золотыми крыльями бабочки](../assets/readme-banner.jpg)

# Ход Project Monarch

[English](progress.md) | [О проекте](../README.ru.md) | [Архитектура](architecture.md)

**Первая игра работает на телефоне.** OpenTTD, обычная игра для ПК, идёт на Xiaomi Mi 11 Ultra: касания работают, звук есть, счётчик телефона показывает 120 FPS.

Состояние на 28 декабря 2026 года.

## Сейчас: запуск Brick Rigs

Игра собрана с настоящими библиотеками физики и Steam. Готовится запуск с её данными и сравнение с оригиналом. Файлов игры в репозитории нет.

| | Шаг | Подробности |
|---|---|---|
| ✅ | OpenTTD работает на Mi 11 Ultra | Касания, звук, 120 FPS по счётчику телефона |
| ✅ | Исправлены разрывы картинки | На сервере рваных кадров больше нет, подтверждения с телефона ещё нет |
| ✅ | Brick Rigs собрана с библиотеками физики и Steam | Библиотеки физики загружаются |
| 🔄 | Запуск Brick Rigs с данными игры | |
| ⬜ | Сравнение скорости на телефоне с Box64 и родной версией | |

## OpenTTD на Mi 11 Ultra

![OpenTTD на телефоне: завод на зелёной карте и открытое окно с описанием завода](progress/phone-openttd.webp)

*Кадр из записи экрана телефона.*

120 FPS показал счётчик в настройках разработчика. Замера с другими программами на телефоне ещё не было, поэтому сравнивать скорость пока не с чем.

Сама картинка сверена с оригиналом на сервере: шесть одинаковых действий, семь снимков, ни одного отличающегося пикселя.

## SuperTuxKart: первая 3D-игра на ARM

| Оригинал на x86 | После перевода на ARM |
|---|---|
| ![SuperTuxKart, оригинал: карт на старте трассы](progress/stk-original.webp) | ![SuperTuxKart после перевода: тот же карт на старте трассы](progress/stk-recompiled.webp) |

88% точек почти не отличаются, а на неподвижном участке дороги 99,9%. Остальное меняется в каждой гонке: соперники, часы, дождь и дым. Полная гонка без графики доходит до финиша. Время круга по часам игры: 52,7–59,0 с, у оригинала 52,6–61,1 с.

![Три кадра урока SuperTuxKart: карт едет прямо, влево и вправо](progress/stk-gamepad.webp)

*Урок с геймпадом: прямо, влево, вправо.*

SuperTuxKart пока работает только в эмуляторе. Видеодрайвер там тоже эмулируется, поэтому один кадр рисуется несколько секунд. О скорости на телефоне это ничего не говорит.

## Доказательство: сохранения одинаковые

Одна и та же игра шла на настоящем x86 и в переводе на ARM. Если бы перевод хоть раз ошибся в расчётах, контрольные суммы сохранений разошлись бы. Сравнили 5 сохранений с оживлённой карты заставки и 16 с новой карты, совпали все.

| Карта заставки | x86 | ARM64 |
|---|---|---|
| `autosave0.sav` | `c5e01988` | `c5e01988` |
| `autosave1.sav` | `4a2ec847` | `4a2ec847` |
| `autosave2.sav` | `b6279e5b` | `b6279e5b` |
| `autosave3.sav` | `ca8dec4f` | `ca8dec4f` |
| `autosave4.sav` | `d90f1071` | `d90f1071` |

*Начало контрольной суммы SHA-256.*

<details>
<summary>Все команды, суммы и вывод игры</summary>

```
OpenTTD 13.4 (Ubuntu package openttd 13.4-1build3), 2026-12-27 UTC

The unchanged x86-64 program, 75 of its libraries included, was recompiled to ARM64 by monarchc
and run under qemu-aarch64 on the server. The original ran directly on the server's x86 processor.
Game without window, sound or music; an autosave at the start of every month; savegames stored uncompressed.

== title: the busy map of the title screen, 12000 ticks
$ openttd -v null:ticks=12000 -s null -m null -b 8bpp-simple -g opntitle.dat
SHA-256 of the savegames, original x86:
c5e019888b5faf395dfecb0bfa8fb307f88b6b342d93c6ff9af27bc7c63af7b4  autosave0.sav
4a2ec847aad9a4ba6354235195988ff9e0e10c86d2a844eb8e892d50d147c8dc  autosave1.sav
b6279e5b7efb72e302862017bad9398919b5ed45b296a703817f2bb9c1973666  autosave2.sav
ca8dec4fe0f3a4420c152f94e543ac3e11a769e0d2d6d56b0ed9a560b4e5f7fd  autosave3.sav
d90f10715e6c894b783f866d443b61ca2284bf759b0226cf732c64d9df5b687a  autosave4.sav
SHA-256 of the savegames, recompiled ARM64:
c5e019888b5faf395dfecb0bfa8fb307f88b6b342d93c6ff9af27bc7c63af7b4  autosave0.sav
4a2ec847aad9a4ba6354235195988ff9e0e10c86d2a844eb8e892d50d147c8dc  autosave1.sav
b6279e5b7efb72e302862017bad9398919b5ed45b296a703817f2bb9c1973666  autosave2.sav
ca8dec4fe0f3a4420c152f94e543ac3e11a769e0d2d6d56b0ed9a560b4e5f7fd  autosave3.sav
d90f10715e6c894b783f866d443b61ca2284bf759b0226cf732c64d9df5b687a  autosave4.sav
result: all identical

== seed777: a new map with the random number 777, 40000 ticks
$ openttd -v null:ticks=40000 -s null -m null -b 8bpp-simple -g -G 777
SHA-256 of the savegames, original x86:
d1367c114eb2c74b73014845a4226381de4ed17fabb1195c161e655ee71beb91  autosave0.sav
70bdffa2c2657f4b461d4b4f1ae0e7acb64edf8d1cf55d3961ff789bec9126c8  autosave1.sav
49067492f5eee50ad227b0599621eb1f7851fc99ff005ba169a2c5aef3de8013  autosave10.sav
41ba0c5e1be3fdd151daa49d76e213359dcd5743836eb27f8e2fe69dbb5067de  autosave11.sav
29260c59ea8044e3b75b04447cd2f7d132ff5ad40f5f2bf5949aba81dafad1cc  autosave12.sav
63f04737b57c23a58ae6170f238930ee3ffd2012a9c03402dfe6034148b7de89  autosave13.sav
b4f94c04fee54a5256e1501c08a8deebcf2234ece431def7905f2b5b827cbc91  autosave14.sav
6a82f51314293efe180f4a843eb1183cc9fc6dc4c0f85184ac11f8cf866d7a12  autosave15.sav
dc54cba05a7abac921bc1613fce854069f7b00d67e05560d3031dcd4fcd0dc85  autosave2.sav
8a07c18e252359000822f820bc1586d759acac96ba9f50dd70ec2abc5e952395  autosave3.sav
3664da4ee8d6a5e54e7818d3a4bef82c2f721f2a4d3cce29ae25ef2e9f442c30  autosave4.sav
44e809ff14d30a4eea582e047c05778b5d7de8ee941df27604fbd6e64caac2ee  autosave5.sav
a883fb3d46234e8578048e16e1b61a527dd4000f48f22a307d3585bbb81c0194  autosave6.sav
c37c7741b79af891e33bf8dc10463ecc953c373439c3545b73bc4603794efa9a  autosave7.sav
b76fa0902a6c887f013c487237195edec4502b2ac476758b8d431c8b164611d1  autosave8.sav
ed3bb4ef236e517f579b2073770ffe3c73c886f1deca522e3f01d5df4128053b  autosave9.sav
SHA-256 of the savegames, recompiled ARM64:
d1367c114eb2c74b73014845a4226381de4ed17fabb1195c161e655ee71beb91  autosave0.sav
70bdffa2c2657f4b461d4b4f1ae0e7acb64edf8d1cf55d3961ff789bec9126c8  autosave1.sav
49067492f5eee50ad227b0599621eb1f7851fc99ff005ba169a2c5aef3de8013  autosave10.sav
41ba0c5e1be3fdd151daa49d76e213359dcd5743836eb27f8e2fe69dbb5067de  autosave11.sav
29260c59ea8044e3b75b04447cd2f7d132ff5ad40f5f2bf5949aba81dafad1cc  autosave12.sav
63f04737b57c23a58ae6170f238930ee3ffd2012a9c03402dfe6034148b7de89  autosave13.sav
b4f94c04fee54a5256e1501c08a8deebcf2234ece431def7905f2b5b827cbc91  autosave14.sav
6a82f51314293efe180f4a843eb1183cc9fc6dc4c0f85184ac11f8cf866d7a12  autosave15.sav
dc54cba05a7abac921bc1613fce854069f7b00d67e05560d3031dcd4fcd0dc85  autosave2.sav
8a07c18e252359000822f820bc1586d759acac96ba9f50dd70ec2abc5e952395  autosave3.sav
3664da4ee8d6a5e54e7818d3a4bef82c2f721f2a4d3cce29ae25ef2e9f442c30  autosave4.sav
44e809ff14d30a4eea582e047c05778b5d7de8ee941df27604fbd6e64caac2ee  autosave5.sav
a883fb3d46234e8578048e16e1b61a527dd4000f48f22a307d3585bbb81c0194  autosave6.sav
c37c7741b79af891e33bf8dc10463ecc953c373439c3545b73bc4603794efa9a  autosave7.sav
b76fa0902a6c887f013c487237195edec4502b2ac476758b8d431c8b164611d1  autosave8.sav
ed3bb4ef236e517f579b2073770ffe3c73c886f1deca522e3f01d5df4128053b  autosave9.sav
result: all identical

== output of the recompiled game, title
dbg: [script] The savegame has an AI by the name 'SuperSimpleAI', version 19 which is no longer available.
dbg: [script] A random other AI will be loaded in its place.
dbg: [script] The savegame has an AI by the name 'SuperSimpleAI', version 19 which is no longer available.
dbg: [script] A random other AI will be loaded in its place.
dbg: [script] The savegame has an GameScript by the name 'Intro Game Tools', version 1 which is no longer available.
dbg: [script] This game will continue to run without GameScript.
```

</details>

## Команд меньше, чем у Box64, но больше, чем у родной версии

**Это число команд процессора, а не время.** Посчитано в эмуляторе QEMU на OpenTTD, в миллиардах, меньше лучше. На телефоне такого сравнения ещё не было, там разница может быть другой.

| Работа | Родная ARM-версия | Monarch | Box64 |
|---|---:|---:|---:|
| Запуск и 100 тактов карты заставки | 1,60 | **2,43** | 7,31 |
| Следующие 500 тактов той же карты | 1,99 | **3,14** | 4,12 |
| Новая карта, 2000 тактов | 1,35 | **1,97** | 6,08 |

- Box64 переводит код во время игры, поэтому особенно проигрывает на запуске.
- Он запущен с обычными настройками и не соблюдает порядок памяти x86, а Monarch соблюдает. Зато системная библиотека у Box64 родная, а у Monarch переведена.
- Monarch заранее настроен по карте заставки, новую карту он не видел. Без этой настройки запуск требует 5,55 млрд команд.

## Пять этапов до цели

| | Этап | Состояние | Что входит |
|---|---|---|---|
| 1 | Компилятор | Почти готов | Переводит код x86 в ARM64. Осталось убрать лишние обращения к памяти и сравнить скорость с FEX на телефоне. |
| 2 | OpenTTD | Идёт сейчас | Работает на телефоне с касаниями и звуком. Осталось сравнить скорость с конкурентами. Цель: час игры без сбоев. |
| 3 | Brick Rigs | Начато | Первая игра из Steam. Нужны графика Vulkan, управление, звук и вход в Steam. Цель: 20 минут без сбоев. |
| 4 | Скорость и приложение | Потом | Ускорение, нагрев, интерфейс и сравнение с лучшим конкурентом в той же сцене. |
| 5 | Euro Truck Simulator 2 | Потом | Проверка файла игры и первая поездка. |

## Сколько кода игр переводится

| Игра | Функций переводится |
|---|---:|
| Brick Rigs | **99,8%** |
| OpenTTD | 100% |
| SuperTuxKart | 100% |

При первом запуске, без данных игры, графики и Steam, Brick Rigs прошла 14 577 функций в 15 потоках и упала там же, где без этих данных падает оригинал, с теми же сообщениями. До меню ещё не дошло.

## Размер переведённого кода OpenTTD

Во сколько раз он больше исходного x86, который занимает 6,4 МБ. Меньше лучше. Это размер, а не скорость.

| Версия | Размер |
|---|---:|
| Первая | 3,1× |
| После сокращения вызовов | 2,2× |
| С исключениями C++ | 3,5× |
| После сжатия | 2,2× |
| **Сейчас, с прямыми вызовами** | **2,6×** |

Прямые вызовы подняли размер с 14,0 до 16,6 МБ, зато игра выполняет меньше команд.

## Перевод сверен с настоящим процессором x86

- **1795** тестов инструкций совпали, по 2000 случайных наборов данных в каждом.
- **2 из 2** готовых библиотек, zlib и SQLite, после перевода дают побайтно тот же результат.
- **7550** намеренно испорченных файлов прошли без сбоев после исправления одной найденной ошибки.
- **0** утечек памяти и гонок потоков найдено в компиляторе.

Эти проверки шли на компьютере, в эмуляторе ARM (QEMU), а не на телефоне.

## Чего мы ещё не знаем

- **Скорость тяжёлых игр на телефоне.** OpenTTD показывает 120 FPS, но она лёгкая. Ни одна 3D-игра на Mi 11 Ultra ещё не запускалась.
- **Выигрыш у конкурентов.** С FEX ещё не сравнивали, с Box64 сравнили только число команд. Наша планка: быстрее FEX хотя бы в 1,3 раза.
- **Хватит ли видеочипа для Brick Rigs.** По оценке, Adreno 660 слабее минимальной видеокарты игры, GTX 960. Скорее всего, понадобятся низкие настройки.
- **Проверка покупки Steam на Android.** Пройдёт ли она, станет ясно на этапе Brick Rigs.

## Что произошло

### 28 декабря 2026

- Загружаются библиотеки с выравниванием на 2 МБ. Так собраны библиотеки физики и Steam в Brick Rigs. [Коммит 2de8176](https://github.com/zaverty-arch/project-monarch/commit/2de8176)
- Кадр передаётся на экран через общую память: на компьютере 0,2 мс вместо 0,9 мс. На телефоне ещё не проверено. [Коммит 607d574](https://github.com/zaverty-arch/project-monarch/commit/607d574)
- OpenTTD работает на Mi 11 Ultra: касания и звук есть, счётчик телефона показывает 120 FPS.
- Исправлены разрывы картинки: на экран попадали недорисованные кадры, теперь только готовые. [Коммит a506772](https://github.com/zaverty-arch/project-monarch/commit/a506772)
- Исправлена ошибка, из-за которой OpenTTD на телефоне не слушалась касаний. Её повторили на сервере: старая версия записала 122 тысячи сбоев, новая ни одного. [Коммит b4b5390](https://github.com/zaverty-arch/project-monarch/commit/b4b5390)
- OpenTTD впервые запустилась на настоящем телефоне. Управление ещё не работало.
- Медленным способом теперь переводятся 16 функций OpenTTD вместо 462 и 2 функции SuperTuxKart вместо 255. Число команд от этого почти не изменилось. 19 сохранений из 19 совпали с оригиналом. [Коммит c653b6b](https://github.com/zaverty-arch/project-monarch/commit/c653b6b)
- Играми можно управлять геймпадом, а камеру поворачивать пальцем. Камера проверена пока только на тестовой программе. [Коммит dc09b1b](https://github.com/zaverty-arch/project-monarch/commit/dc09b1b)
- Исправлена ошибка компилятора, из-за которой SuperTuxKart закрывалась в главном меню. Тесты прошли, 12 из 12. [Коммит e583be8](https://github.com/zaverty-arch/project-monarch/commit/e583be8)
- Игра с Vulkan переживает сворачивание приложения: у гонки SuperTuxKart на 15 секунд отняли окно, после возврата она продолжилась. Проверено в эмуляторе. [Коммит 68618a6](https://github.com/zaverty-arch/project-monarch/commit/68618a6)
- Проверка по правилам загрузчика Android нашла 4 библиотеки, которые на телефоне не открылись бы. Исправлено. На новой карте больше нет медленных починок обращений к памяти. [Коммит f93da52](https://github.com/zaverty-arch/project-monarch/commit/f93da52)
- Собрано приложение для Android с OpenTTD внутри: свои окно, касания и звук. Сначала выбрали протокол Wayland, но он не подошёл для игр, которые рисуют процессором, поэтому взяли X11. [Коммит 28b9a29](https://github.com/zaverty-arch/project-monarch/commit/28b9a29)
- Среда, в которой работают переведённые игры, собирается для Android. Три тестовые программы и 8 сохранений OpenTTD совпали с оригиналом. [Коммит f32d619](https://github.com/zaverty-arch/project-monarch/commit/f32d619)
- SuperTuxKart, первая 3D-игра, переведена целиком и ведёт гонку в окне. По пути найдены и исправлены четыре ошибки компилятора, на каждую есть тест. [Коммит bbc8301](https://github.com/zaverty-arch/project-monarch/commit/bbc8301)
- Готов мост Vulkan: переведённые программы рисуют 3D через родной ARM-драйвер. Тестовый рисунок совпал до пикселя, готовая программа vkcube показала вращающийся куб. [Коммит 168e900](https://github.com/zaverty-arch/project-monarch/commit/168e900)
- Файл Brick Rigs переведён и впервые запущен в эмуляторе. Без данных игры он дошёл до того же места, что оригинал. Одно отличие: список вызовов при сбое у нас пока пустой. Компилятор научился предвидеть часть невыровненных обращений к памяти: вместе с записью с пробного запуска это сократило их починки в Brick Rigs со 123 995 до 609. [Коммит 26efcb2](https://github.com/zaverty-arch/project-monarch/commit/26efcb2)
- OpenTTD открылась в окне и отвечает на мышь и клавиатуру, 7 снимков совпали с оригиналом до пикселя. Пробная сборка с ослабленным порядком памяти в стеке дала только 2%, поэтому отложена до замера на телефоне. [Коммит 84727c3](https://github.com/zaverty-arch/project-monarch/commit/84727c3)
- Игра и библиотеки вызывают друг друга напрямую: в самой игре команд стало на 10% меньше, 21 сохранение из 21 совпало. Код вырос с 14,0 до 16,6 МБ. Идею передавать меньше регистров неизвестным функциям отбросили: выигрыш меньше 1%. [Коммит 179be38](https://github.com/zaverty-arch/project-monarch/commit/179be38)
- Загрузка карты в OpenTTD требует в 3,4 раза меньше команд ARM. 13 сохранений из 13 совпали с оригиналом. Сделано первое сравнение с родной версией и Box64. [Коммит e1d385a](https://github.com/zaverty-arch/project-monarch/commit/e1d385a)
- Код OpenTTD для ARM уменьшен с 22 до 14 МБ, все 21 сохранение снова совпали. [Коммит 83c0d5b](https://github.com/zaverty-arch/project-monarch/commit/83c0d5b)
- Запуск целых программ загружен в GitHub вместе с тестами. Ещё 9 сохранений OpenTTD совпали с оригиналом. Обратная сторона: из-за исключений C++ код игры вырос с 14,0 до 22,0 МБ. [Коммит f252602](https://github.com/zaverty-arch/project-monarch/commit/f252602)
- Первая игра работает целиком: OpenTTD 13.4 без окна. 21 сохранение из 21 совпало с оригиналом до байта.
- Впервые заработали целые программы: вместе с системными библиотеками они переведены в ARM64 и дают тот же вывод, что на настоящем x86. Проверены текст, исключения C++, потоки, сигналы и файлы. По пути исправлены зависание при быстром завершении потока и ошибка в копировании памяти.
- Написаны системные вызовы, потоки и сигналы.
- Функции передают друг другу только нужные данные, код ARM стал примерно на треть меньше. Добавлены инструкции, которых не хватало Brick Rigs. [Коммит 67d37e5](https://github.com/zaverty-arch/project-monarch/commit/67d37e5)
- Разобран файл Brick Rigs: внутри Unreal Engine 4.27 и графика Vulkan.

### 27 декабря 2026

- Готова первая версия компилятора с проверками на настоящем x86. [Коммит b05789a](https://github.com/zaverty-arch/project-monarch/commit/b05789a)
- В GitHub загружены архитектура и первые опыты. [Коммит d20cfa2](https://github.com/zaverty-arch/project-monarch/commit/d20cfa2)

---

На снимках игры [OpenTTD](https://www.openttd.org/) и [SuperTuxKart](https://supertuxkart.net/). Их графика принадлежит авторам и распространяется по лицензиям этих проектов.
