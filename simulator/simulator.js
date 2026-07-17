"use strict";

const PET_URL = "../assets/moku/pet.json";
const DEMO_INTERVAL_MS = 2500;

const canvas = document.querySelector("#screen");
const context = canvas.getContext("2d", { alpha: false });
const stateName = document.querySelector("#state-name");
const frameNumber = document.querySelector("#frame-number");
const fpsValue = document.querySelector("#fps");
const playMode = document.querySelector("#play-mode");
const stateButtons = document.querySelector("#state-buttons");
const autoDemo = document.querySelector("#auto-demo");
const deviceButton = document.querySelector("#device-button");
const errorBox = document.querySelector("#error");

let manifest;
let sheet;
let currentState = "idle";
let stateStartedAt = 0;
let currentFrame = -1;
let demoIndex = 0;
let nextDemoAt = 0;
let workingTimeout;

function loadImage(url) {
  return new Promise((resolve, reject) => {
    const image = new Image();
    image.onload = () => resolve(image);
    image.onerror = () => reject(new Error(`无法加载图片：${url}`));
    image.src = url;
  });
}

function updateButtonSelection() {
  for (const button of stateButtons.querySelectorAll("button")) {
    button.classList.toggle("active", button.dataset.state === currentState);
  }
}

function setState(nextState, now = performance.now()) {
  if (!manifest.animations[nextState]) {
    throw new Error(`未知状态：${nextState}`);
  }

  currentState = nextState;
  stateStartedAt = now;
  currentFrame = -1;
  const clip = manifest.animations[currentState];

  stateName.textContent = currentState.toUpperCase();
  fpsValue.textContent = `${clip.fps} FPS`;
  playMode.textContent = clip.loop ? "LOOP" : `ONCE → ${(clip.next || "HOLD").toUpperCase()}`;
  updateButtonSelection();
}

function drawFrame(frame) {
  const clip = manifest.animations[currentState];
  const sprite = manifest.sprite;
  const sourceX = frame * sprite.frameWidth;
  const sourceY = clip.row * sprite.frameHeight;

  context.fillStyle = "#000";
  context.fillRect(0, 0, canvas.width, canvas.height);
  context.drawImage(
    sheet,
    sourceX,
    sourceY,
    sprite.frameWidth,
    sprite.frameHeight,
    0,
    0,
    manifest.screen.width,
    manifest.screen.height,
  );
  frameNumber.textContent = `${frame + 1} / ${clip.frames}`;
}

function tick(now) {
  const clip = manifest.animations[currentState];
  const elapsed = now - stateStartedAt;
  const rawFrame = Math.floor(elapsed / (1000 / clip.fps));

  if (!clip.loop && rawFrame >= clip.frames) {
    if (clip.next) {
      setState(clip.next, now);
    }
  } else {
    const frame = clip.loop ? rawFrame % clip.frames : rawFrame;
    if (frame !== currentFrame) {
      currentFrame = frame;
      drawFrame(frame);
    }
  }

  if (autoDemo.checked && now >= nextDemoAt) {
    const states = Object.keys(manifest.animations);
    setState(states[demoIndex % states.length], now);
    demoIndex += 1;
    nextDemoAt = now + DEMO_INTERVAL_MS;
  }

  requestAnimationFrame(tick);
}

function buildControls() {
  const states = Object.keys(manifest.animations);
  states.forEach((state, index) => {
    const button = document.createElement("button");
    button.type = "button";
    button.dataset.state = state;
    button.textContent = `${index + 1}. ${state.toUpperCase()}`;
    button.addEventListener("click", () => setState(state));
    stateButtons.append(button);
  });

  autoDemo.addEventListener("change", () => {
    demoIndex = 0;
    nextDemoAt = performance.now();
  });
}

function startListening() {
  deviceButton.classList.add("is-pressed");
  setState("listening");
}

function stopListening() {
  deviceButton.classList.remove("is-pressed");
  if (currentState === "listening") {
    setState("idle");
  }
}

function installInputSimulation() {
  deviceButton.addEventListener("pointerdown", (event) => {
    event.preventDefault();
    deviceButton.setPointerCapture(event.pointerId);
    startListening();
  });
  deviceButton.addEventListener("pointerup", stopListening);
  deviceButton.addEventListener("pointercancel", stopListening);

  document.addEventListener("keydown", (event) => {
    if (event.repeat || event.target instanceof HTMLInputElement) {
      return;
    }

    if (event.code === "Space") {
      event.preventDefault();
      startListening();
      return;
    }

    const number = Number(event.key);
    const states = Object.keys(manifest.animations);
    if (number >= 1 && number <= states.length) {
      setState(states[number - 1]);
      return;
    }

    if (event.key.length === 1) {
      setState("working");
      window.clearTimeout(workingTimeout);
      workingTimeout = window.setTimeout(() => {
        if (currentState === "working") {
          setState("idle");
        }
      }, 1300);
    }
  });

  document.addEventListener("keyup", (event) => {
    if (event.code === "Space") {
      event.preventDefault();
      stopListening();
    }
  });
}

async function main() {
  try {
    const response = await fetch(PET_URL, { cache: "no-store" });
    if (!response.ok) {
      throw new Error(`无法加载宠物配置：HTTP ${response.status}`);
    }
    manifest = await response.json();

    canvas.width = manifest.screen.width;
    canvas.height = manifest.screen.height;
    context.imageSmoothingEnabled = true;
    sheet = await loadImage(`../assets/moku/${manifest.sprite.path}`);

    const expectedWidth = manifest.sprite.frameWidth * manifest.sprite.columns;
    const expectedHeight = manifest.sprite.frameHeight * manifest.sprite.rows;
    if (sheet.width !== expectedWidth || sheet.height !== expectedHeight) {
      throw new Error(
        `精灵图尺寸错误：需要 ${expectedWidth}×${expectedHeight}，实际 ${sheet.width}×${sheet.height}`,
      );
    }

    buildControls();
    installInputSimulation();
    setState("idle");
    requestAnimationFrame(tick);
  } catch (error) {
    console.error(error);
    errorBox.textContent = `${error.message}。请通过本地 HTTP 服务打开模拟器。`;
  }
}

main();
