import { problemsOf, summaryOf } from "./problems.js";

const kFirst = 20;  // logs that are read at once
const $ = (id) => document.getElementById(id);
const kKinds = { crash: "после вылета", problem: "после ошибки", manual: "клавиша Log" };
let key = localStorage.getItem("key") ?? "";

// Logs are the words of strangers: they only ever become text, never HTML.
function make(tag, className, text, ...children) {
  const e = document.createElement(tag);
  if (className) e.className = className;
  if (text) e.textContent = text;
  e.append(...children);
  return e;
}

async function ask(path) {
  const answer = await fetch(path, { headers: { authorization: `Bearer ${key}` }, cache: "no-store" });
  if (answer.ok) return answer;
  throw Object.assign(new Error(`Сервер ответил ${answer.status}`), { status: answer.status });
}

function problem({ level, title, what, cases, lines }) {
  const head = make("summary", "", "", make("b", "", title), cases > 1 ? make("span", "count", ` ${cases} разных`) : "", make("span", "what", what));
  return make("details", `problem level${level}`, "", head, make("pre", "", lines.join("\n")));
}

function card(log) {
  const time = new Date(log.time).toLocaleString("ru", { day: "numeric", month: "long", hour: "2-digit", minute: "2-digit" });
  const build = String(log.build ?? "").match(/^\d{1,4}(?=[0-9a-f]{7}$)/)?.[0] ?? log.build;
  const title = make("h2", "", time), about = make("p", "about", `Сборка ${build}, ${kKinds[log.kind] ?? log.kind}`), list = make("div");
  const e = make("article", "", "", title, about, list);
  const show = async () => {
    list.replaceChildren(make("p", "about", "Читаю…"));
    try {
      const text = await (await ask(`/v1/logs/${log.id}`)).text();
      const { game, driver, ending } = summaryOf(text, log.kind), problems = problemsOf(text);
      if (game) title.textContent = `${game}${ending ? `: ${ending}` : ""}`, about.textContent = [time, about.textContent.replace("Сборка", "сборка"), driver].filter(Boolean).join(", ");
      const all = make("details", "whole", "", make("summary", "", "Весь лог"));
      all.addEventListener("toggle", () => { if (all.open && !all.querySelector("pre")) all.append(make("pre", "", text)); });
      const save = make("a", "", "Скачать");
      save.href = URL.createObjectURL(new Blob([text], { type: "text/plain" }));
      save.download = `monarch-${log.id}.txt`;
      list.replaceChildren(...problems.map(problem), ...(problems.length ? [] : [make("p", "fine", "Известных ошибок в этом логе нет.")]), all, save);
    } catch (error) {
      const again = make("button", "", "Повторить");
      again.addEventListener("click", show);
      list.replaceChildren(make("p", "wrong", error.message), again);
    }
  };
  return { e, show };
}

async function load() {
  $("state").textContent = "Загружаю…";
  try {
    const { logs } = await (await ask("/v1/logs")).json();
    $("enter").hidden = true;
    $("board").hidden = false;
    localStorage.setItem("key", key);
    const cards = logs.reverse().map(card);
    $("logs").replaceChildren(...cards.map((c) => c.e));
    $("state").textContent = logs.length ? `Логов: ${logs.length}. Каждый хранится 30 дней.` : "Логов пока нет.";
    for (const c of cards.slice(0, kFirst)) await c.show();
    for (const c of cards.slice(kFirst)) {
      const open = make("button", "", "Показать");
      open.addEventListener("click", () => { open.remove(); c.show(); });
      c.e.append(open);
    }
  } catch (error) {
    if (error.status !== 401 && error.status !== 429) return void ($("state").textContent = `${error.message}. Попробуйте ещё раз.`);
    $("board").hidden = true;
    $("enter").hidden = false;
    $("wrong").textContent = !key ? "" : error.status === 429 ? "Слишком много попыток, подождите минуту." : "Пароль не подошёл.";
  }
}

$("enter").addEventListener("submit", (event) => {
  event.preventDefault();
  key = $("password").value.trim();
  if (/^[\x21-\x7e]+$/.test(key)) load();
  else $("wrong").textContent = "В пароле могут быть только латинские буквы, цифры и знаки без пробелов.";
});
$("again").addEventListener("click", load);
$("leave").addEventListener("click", () => { localStorage.removeItem("key"); location.reload(); });
if (key) load();
else $("enter").hidden = false;
