import assert from "node:assert/strict";
import { test } from "node:test";
import { problemsOf, summaryOf } from "../public/problems.js";

const log = `monarch: build 85 (0c85b7f)
monarch: the last game:
monarch: the game is /home/steam/steamapps/common/Brick Rigs/BrickRigs/Game
monarch: Vulkan 1.1.128 on Adreno (TM) 660, driver 80212000
monarch: the driver refuses pipeline a-b with -13: x
monarch: the driver refuses pipeline a-c with -13: x
monarch: pipeline a-b draws nothing, the game goes on
monarch: vkAllocateDescriptorSets says -1000069000
monarch: the game ended with code 0
monarch: Steam:
monarch: the game ended with code 0
`;

test("each kind of problem is there once, the worst first", () => {
  const found = problemsOf(log);
  assert.deepEqual(found.map((p) => [p.level, p.cases]), [[1, 2], [1, 1], [0, 1]]);
  assert.equal(problemsOf(log + "monarch: signal 11, address 0x0\n")[0].title, "Игра вылетела");
  assert.equal(problemsOf("monarch: vkQueueSubmit says -4\n")[0].level, 2);
  assert.equal(problemsOf("monarch: vkQueueSubmit says -77\n")[0].level, 1);
  const unreal = "LowLevelFatalError [File:Unknown] [Line: 958] \nVulkanRHI::vkDeviceWaitIdle(Device) failed, VkResult=-4\nSignal 11 caught.\n";
  assert.equal(problemsOf(unreal).filter((p) => p.level === 2).length, 3);
  assert.equal(summaryOf(unreal, "manual").ending, "оборвалась");
  assert.deepEqual(problemsOf("monarch: build 85\nmonarch: the game ended with code 0\n"), []);
});

test("the summary names the game and its end", () => {
  assert.deepEqual(summaryOf(log, "manual"), { game: "Brick Rigs", driver: "Adreno (TM) 660", ending: "закрылась нормально" });
  assert.equal(summaryOf("monarch: build 86\n", "crash").ending, "оборвалась");
});

test("a repaired shader is no fault, a lost graphics chip is one", () => {
  const refused = "monarch: the driver refuses pipeline a-b-c with -13: x\n";
  assert.equal(problemsOf(refused)[0].level, 1);
  assert.deepEqual(problemsOf(refused + "monarch: pipeline a-b-c: the driver takes it with a plain geometry shader\n").map((p) => p.level), [0]);
  const lost = problemsOf("monarch: the graphics processor is lost, says vkQueueSubmit\nmonarch: command buffer 3: 9 commands, 4 have ended, 5 have begun: draw\nmonarch: vkQueueSubmit says -4\n");
  assert.deepEqual(lost.map((p) => [p.level, p.lines.length]), [[2, 3]]);
});

test("the way to draw is no fault, a crash inside the driver is one", () => {
  const way = "monarch: Vulkan 1.3.335 on Turnip, driver 1\nmonarch: way 2 of 4 to draw: without tiles, step by step\n";
  assert.deepEqual(problemsOf(way), []);
  assert.equal(summaryOf(way, "crash").driver, "Turnip, способ рисования 2 из 4 (без плиток, по шагам)");
  assert.deepEqual(problemsOf("monarch: signal 11, address 0x20\nmonarch: in the middle of vkCmdDraw\n").map((p) => p.level), [2, 2]);
});

test("a game that was swiped away did not break off", () => {
  const end = "monarch: how the app ended: [ApplicationExitInfo(timestamp=12/31/26, 7:04PM pid=1 process=a.b:game reason=10 (USER REQUESTED) subreason=21 (FORCE STOP) description=stop a.b due to SwipeUpClean state=empty)\n";
  assert.equal(summaryOf(end, "crash").ending, "приложение смахнули");
  assert.equal(summaryOf("monarch: signal 11, address 0x3\n" + end, "crash").ending, "оборвалась");
});

test("speed is no fault, a black screen is one", () => {
  const run = "monarch: Vulkan 1.3.335 on Turnip, driver 1\nmonarch: 12 pictures a second, the longest took 90 ms\nmonarch: 31 pictures a second, the longest took 90 ms\nmonarch: 30 pictures a second, the longest took 90 ms\nmonarch: 40 of 100 points of the picture are black\nmonarch: closed by hand\n";
  assert.deepEqual(problemsOf(run), []);
  assert.deepEqual(summaryOf(run, "problem"), { game: "", driver: "Turnip, обычно 30 кадров в секунду", ending: "приложение смахнули" });
  assert.equal(problemsOf("monarch: 100 of 100 points of the picture are black\n")[0].level, 1);
});
