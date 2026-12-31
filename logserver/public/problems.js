// Finds in a log of Monarch what went wrong and says it in plain Russian.
// Levels: 2 the game cannot be played on, 1 something does not work, 0 good to know.

const kVulkan = {
  "-1000069000": [0, "Игре не хватило набора ресурсов Vulkan", "Обычно игра сама берёт новый набор и продолжает."],
  "-1000001004": [0, "Окно игры изменилось", "Так бывает после возврата в игру. Окно создаётся заново."],
  "1000001003": [0, "Окно игры изменилось", "Так бывает после поворота или возврата в игру."],
  "-1000000000": [2, "Видеодрайвер потерял окно игры", "Рисовать больше некуда."],
  "-4": [2, "Видеочип перестал отвечать", "После этого игра не может рисовать. Строки command buffer говорят, чем он был занят."],
  "-1": [1, "Не хватило памяти", "Видеодрайвер не получил обычную память."],
  "-2": [1, "Не хватило видеопамяти", "Видеодрайвер не получил память для картинки."],
};

// What to look for, how bad it is, what it is called, what it means. The first group is what differs between cases.
const kRules = [
  [/^monarch: cannot go on: (.*)/, 2, "Monarch не смог продолжить", "Причина написана в самой строке."],
  [/^monarch: (signal \d+), /, 2, "Игра вылетела", "Код игры или Monarch обратился туда, куда нельзя, или игра остановила себя сама."],
  [/^Signal (\d+) caught/, 2, "Игра вылетела", "Код игры или Monarch обратился туда, куда нельзя, или игра остановила себя сама."],
  [/^(?:LowLevelFatalError|Fatal error)/, 2, "Игра сама остановилась из-за ошибки", "Причина обычно в соседней строке лога."],
  [/^GameThread timed out waiting for RenderThread/, 2, "Игра решила, что рисование зависло", "Она ждала картинку 60 секунд и закрыла себя. Так бывает, если её надолго свернули."],
  [/^monarch: the game needs (.*), and Monarch does not know/, 2, "Не хватает библиотеки", "Игре нужен файл, который Monarch не умеет скачать сам."],
  [/^monarch: (?:the game's window did not open|cannot open the game's window|no pictures of .*)/, 2, "Окно игры не открылось", "Картинки не будет."],
  [/^monarch: (?:the graphics processor is lost|command buffer \d+: |the driver has no markers)/, 2, ...kVulkan["-4"].slice(1)],
  [/^monarch: it was not translated: (.*)/, 1, "Часть игры не удалось перевести", "Причина написана в самой строке."],
  [/^monarch: the video driver says: (.*)/, 1, "Замечание видеодрайвера", "Драйвер сам написал, что ему не понравилось."],
  [/^monarch: (?:9[5-9]|100) of 100 points of the picture are black/, 1, "Экран чёрный", "Игра рисует, но на картинке почти ничего нет. Во время загрузки это нормально."],
  [/^monarch: the game starts once more/, 0, "Игра запущена ещё раз", "После сбоя видеочипа Monarch пробует рисовать другим способом."],
  [/^monarch: in the middle of (\S+)/, 2, "Игра вылетела внутри видеодрайвера", "В строке названа функция Vulkan, во время которой это случилось."],
  [/^monarch: (?:Android gives no place|no memory) for the controls/, 1, "На экране нет кнопок управления", "Android не дал для них места или памяти."],
  [/^monarch: the own video driver does not start: (.*)/, 1, "Свой видеодрайвер не запустился", "В этом случае работает заводской."],
  [/^monarch: the driver refuses pipeline (\S+) with/, 1, "Видеодрайвер отказался от части графики", "Драйвер телефона не принял способ рисования, который просит игра."],
  [/^monarch: pipeline (\S+) draws nothing/, 1, "Часть картинки не рисуется", "Игра идёт дальше, но какие-то предметы или эффекты не видны."],
  [/^monarch: a window of the game says: (.*)/, 1, "Игра показала сообщение", "Текст сообщения есть в строке."],
  [/^monarch: (system call \d+|X11 request \d+) is not supported/, 1, "Monarch ещё не умеет то, что просит игра", "Игра может продолжать без этого."],
  [/^monarch: import (\S+) has no native version/, 1, "Monarch ещё не умеет то, что просит игра", "Нужной функции пока нет."],
  [/^monarch: nothing had led to the code at (\S+)/, 0, "Кусок игры переведён на ходу", "Из-за этого возможна короткая остановка, в следующий раз её не будет."],
];

/** The problems of a log, the worst first: {level, title, what, cases, lines}. */
export function problemsOf(text) {
  const found = new Map();
  const add = (level, title, what, name, line) => {
    const one = found.get(title) ?? { level, title, what, names: new Set(), lines: [] };
    one.level = Math.max(one.level, level);
    if (name) one.names.add(name);
    if (one.lines.length < 20) one.lines.push(line);
    found.set(title, one);
  };
  const repaired = new Set(Array.from(text.matchAll(/^monarch: pipeline (\S+): the driver takes it/gm), (m) => m[1]));
  for (const line of text.split("\n")) {
    const refused = line.match(/^monarch: the driver refuses pipeline (\S+) with/)?.[1];
    if (repaired.has(refused)) {
      add(0, "Графика исправлена на ходу", "Драйвер отказался, Monarch переделал шейдер, и драйвер его принял.", refused, line);
      continue;
    }
    const ended = line.match(/^monarch: the game ended with code (\d+)/);
    if (ended && ended[1] !== "0") add(2, "Игра закрылась с ошибкой", "Игра сама сообщила, что что-то не так.", ended[1], line);
    const vulkan = line.match(/^monarch: (vk\w+) says (-?\d+)/) ?? line.match(/(vk\w+)\(.*\) failed, VkResult=(-?\d+)/);  // the second is Unreal Engine
    if (vulkan) add(...(kVulkan[vulkan[2]] ?? [1, "Видеодрайвер вернул ошибку", "Номер ошибки есть в строке."]), `${vulkan[1]} ${vulkan[2]}`, line);
    for (const [pattern, level, title, what] of kRules) {
      const match = line.match(pattern);
      if (match) add(level, title, what, match[1], line);
    }
  }
  return [...found.values()].map(({ names, ...rest }) => ({ ...rest, cases: Math.max(names.size, 1) })).sort((a, b) => b.level - a.level);
}

const kWays = {
  "without tiles": "без плиток", "without tiles, step by step": "без плиток, по шагам",
  "with layers": "со слоями", "without layers": "без слоёв",
};

/** What the log is about: {game, driver, ending}. */
export function summaryOf(text, kind) {
  const start = text.indexOf("monarch: the last game:\n");
  const end = text.indexOf("\nmonarch: Steam:\n");
  const part = text.slice(start < 0 ? 0 : start, end < 0 ? undefined : end);
  const path = part.match(/^monarch: the game is (.*)$/m)?.[1] ?? "";
  const code = part.match(/^monarch: the game ended with code (\d+)/m)?.[1];
  const way = part.match(/^monarch: way (\d+ of \d+) to draw: (.*)$/m);
  // The newest end stands first. A game that the player has swiped away did not break off.
  const swiped = /^monarch: how the app ended[^:]*: \[ApplicationExitInfo\([^)]*:game reason=10 [^=]*=21 .*?due to SwipeUpClean|^monarch: closed by hand/m.test(text) && !/^(monarch: signal|Signal) \d+/m.test(part);
  const speeds = Array.from(part.matchAll(/^monarch: ([\d.]+) pictures a second/gm), (m) => Math.round(m[1])).sort((a, b) => a - b);
  const speed = speeds.length && `обычно ${speeds[speeds.length >> 1]} кадров в секунду`;
  const driver = part.match(/^monarch: Vulkan \S+ on (.*), driver/m)?.[1] ?? "";
  return {
    game: path.match(/\/common\/([^/]+)/)?.[1] ?? path.split("/").pop(),
    driver: [driver, way && `способ рисования ${way[1].replace("of", "из")} (${kWays[way[2]] ?? way[2]})`, speed].filter(Boolean).join(", "),
    ending: code === "0" ? "закрылась нормально" : code ? `закрылась с кодом ${code}` : swiped ? "приложение смахнули" : kind === "crash" || /^(monarch: signal|Signal) \d+/m.test(part) ? "оборвалась" : "",
  };
}
