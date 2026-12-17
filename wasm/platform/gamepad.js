const Controller = (function() {
  let pollingInterval = null;
  const gamepads = {};
  const gamepadDeadzone = {
    getSettings:function(){return typeof window.getGamepadDeadzoneSettings==='function'?window.getGamepadDeadzoneSettings():{left:0,right:0};},
    isOutside:function(x,y,p){var d=Math.max(0,Math.min(50,Number(p)||0))/100;return Math.sqrt(x*x+y*y)>d;},
    applyVector:function(x,y,p){x=Math.max(-1,Math.min(1,Number(x)||0));y=Math.max(-1,Math.min(1,Number(y)||0));var d=Math.max(0,Math.min(50,Number(p)||0))/100;if(d===0)return{x:x,y:y};var m=Math.sqrt(x*x+y*y);if(m<=d||m===0)return{x:0,y:0};var c=Math.max(Math.abs(x),Math.abs(y)),r=m/c,o=((m-d)/(r-d))*r,s=o/m;return{x:x*s,y:y*s};}
  };
  window.GamepadDeadzone=gamepadDeadzone;
  let gamepadConnectedListener = null;
  let gamepadDisconnectedListener = null;

  class Button {
    constructor(button) {
      this.value = button.value;
      this.pressed = button.pressed;
    }
  }

  class Gamepad {
    constructor(gamepad) {
      this.index = gamepad.index;
      this.buttons = gamepad.buttons.map((button) => new Button(button));
      this.axes = gamepad.axes.slice();
      this.lastSeenPoll = 0;
    }

    analyzeButtonsAndAxes(newButtons, newAxes) {
      if (this.buttons.length !== newButtons.length || this.axes.length !== newAxes.length) {
        console.error('%c[gamepad.js, analyzeButtonsAndAxes]', 'color: gray;', 'Error: New buttons or axes layout does not match the saved one!');
        return false;
      }

      // Most 5 ms polling ticks contain no input changes. Allocate the
      // changes array only when an actual button or axis value changes.
      let changes = null;
      for (let i = 0; i < newButtons.length; ++i) {
        const previous = this.buttons[i];
        const current = newButtons[i];
        if (previous.pressed !== current.pressed || previous.value !== current.value) {
          if (!changes) changes = [];
          changes.push({ type: 'button', index: i, pressed: current.pressed });
          previous.pressed = current.pressed;
          previous.value = current.value;
        }
      }

      for (let i = 0; i < newAxes.length; i++) {
        if (this.axes[i] !== newAxes[i]) {
          if (!changes) changes = [];
          changes.push({ type: 'axis', index: i, value: newAxes[i] });
          this.axes[i] = newAxes[i];
        }
      }

      if (!changes) return false;
      window.dispatchEvent(new CustomEvent('gamepadinputchanged', {
        detail: { gamepadIndex: this.index, changes, axes: this.axes.slice() },
      }));
      return true;
    }
  }

  function gamepadConnected(gamepad) {
    if (!gamepad || gamepad.index == null) return;
    if (gamepads[gamepad.index]) {
      analyzeGamepad(gamepad);
      return;
    }
    gamepads[gamepad.index] = new Gamepad(gamepad);
    window.dispatchEvent(new CustomEvent('esplusgamepadconnected', {
      detail: { gamepadIndex: gamepad.index, id: gamepad.id, buttonCount: gamepad.buttons.length }
    }));
    window.dispatchEvent(new CustomEvent('esplusgamepadstate', {
      detail: {
        gamepadIndex: gamepad.index,
        id: gamepad.id,
        buttons: gamepad.buttons.map((button) => button.value),
        axes: gamepad.axes.slice()
      }
    }));
  }

  function gamepadDisconnected(gamepad) {
    if (!gamepads[gamepad.index]) return;
    delete gamepads[gamepad.index];
    window.dispatchEvent(new CustomEvent('esplusgamepaddisconnected', {
      detail: { gamepadIndex: gamepad.index }
    }));
    // Let navigation release any held/repeated input owned by this controller.
    window.dispatchEvent(new CustomEvent('gamepadinputcleared', {
      detail: { gamepadIndex: gamepad.index },
    }));
  }

  function analyzeGamepad(gamepad) {
    const index = gamepad.index;
    const pGamepad = gamepads[index];

    if (pGamepad && pGamepad.analyzeButtonsAndAxes(gamepad.buttons, gamepad.axes)) {
      // ESPlus needs a snapshot only after an actual input change.
      window.dispatchEvent(new CustomEvent('esplusgamepadstate', {
        detail: {
          gamepadIndex: gamepad.index,
          id: gamepad.id,
          buttons: gamepad.buttons.map((button) => button.value),
          axes: gamepad.axes.slice()
        }
      }));
    }
  }

  function readGamepads() {
    if (navigator.getGamepads) {
      try {
        const list = navigator.getGamepads();
        if (list) return list;
      } catch (error) {}
    }
    if (navigator.webkitGetGamepads) {
      try {
        const list = navigator.webkitGetGamepads();
        if (list) return list;
      } catch (error) {}
    }
    return null;
  }

  let pollSequence = 0;
  function pollGamepads() {
    const current = readGamepads();
    const sequence = ++pollSequence;
    if (current) {
      for (let i = 0; i < current.length; i++) {
        const gamepad = current[i];
        if (!gamepad || !gamepad.connected) continue;
        const index = gamepad.index;
        const existing = gamepads[index];
        if (existing) {
          existing.lastSeenPoll = sequence;
          analyzeGamepad(gamepad);
        } else {
          gamepadConnected(gamepad);
          if (gamepads[index]) gamepads[index].lastSeenPoll = sequence;
        }
      }
    }

    // Mark existing records instead of allocating a connected-map and
    // Object.keys array on every 5 ms polling tick.
    for (const index in gamepads) {
      if (Object.prototype.hasOwnProperty.call(gamepads, index) &&
          gamepads[index].lastSeenPoll !== sequence) {
        gamepadDisconnected({ index: Number(index) });
      }
    }
  }

  function startWatching() {
    if (!pollingInterval) {
      // Register controllers already connected before the first polling tick.
      pollGamepads();
      gamepadConnectedListener = function(e) {
        gamepadConnected(e.gamepad);
      };
      gamepadDisconnectedListener = function(e) {
        gamepadDisconnected(e.gamepad);
      };
      window.addEventListener('gamepadconnected', gamepadConnectedListener);
      window.addEventListener('gamepaddisconnected', gamepadDisconnectedListener);
      pollingInterval = setInterval(pollGamepads, 5);
    }
  }

  function stopWatching() {
    if (pollingInterval) {
      clearInterval(pollingInterval);
      pollingInterval = null;
    }
    if (gamepadConnectedListener) {
      window.removeEventListener('gamepadconnected', gamepadConnectedListener);
      gamepadConnectedListener = null;
    }
    if (gamepadDisconnectedListener) {
      window.removeEventListener('gamepaddisconnected', gamepadDisconnectedListener);
      gamepadDisconnectedListener = null;
    }
  }

  return {
    startWatching,
    stopWatching 
  };
})();
