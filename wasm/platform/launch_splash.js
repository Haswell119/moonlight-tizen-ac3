/* Recreates the launch presentation in the WebApp with a shorter final hold.
 * The Python generator in res/generate-launch-screen.py is the source of truth
 * for geometry, timing, starfield physics and the deterministic random seed.
 */
(function() {
  'use strict';

  var FPS = 60;
  var TOTAL_FRAMES = 396; // 6.6 seconds: shorten the original presentation by 2 seconds.
  var ANIMATED_FRAME_COUNT = 336;
  // Keep a barely perceptible star drift after the logo settles, rather than
  // freezing the background during the final hold and UI hand-off.
  var STAR_HOLD_SPEED = 3.0;
  var SECTOR_INTERVAL_FRAMES = 18;
  var SECTOR_FADE_FRAMES = 18;
  var SECTOR_PHASE_FRAMES = 144;
  var SETTLE_FRAMES = 72;
  var DOLBY_LOGO_FADE_START_FRAME = 246;
  var DOLBY_LOGO_FADE_IN_FRAMES = 30;

  var FRAME_WIDTH = window.MoonlightUiRenderResolution
    ? window.MoonlightUiRenderResolution.baseWidth : 1920;
  var FRAME_HEIGHT = window.MoonlightUiRenderResolution
    ? window.MoonlightUiRenderResolution.baseHeight : 1080;
  // The source SVG/generator geometry is 1280x720; map it into the 1080p scene.
  var DESIGN_SCALE = FRAME_WIDTH / 1280;
  var STAR_SPEED_START = 70.0;
  var STAR_SPEED_END = 3.0;
  var STAR_DECEL_LOG_STRENGTH = 2.5;
  var LOGO_CENTER_X = 639.84 * DESIGN_SCALE;
  var LOGO_CENTER_Y = 274.84 * DESIGN_SCALE;

  function smoothstep(value) {
    value = Math.max(0.0, Math.min(1.0, value));
    return value * value * (3.0 - 2.0 * value);
  }

  function interpolate(start, end, progress) {
    return start + (end - start) * smoothstep(progress);
  }

  function starSpeedForFrame(frameNumber) {
    var progress = Math.max(0.0, Math.min(1.0,
      frameNumber / (ANIMATED_FRAME_COUNT - 1)));
    var normalizedDecay = Math.log1p(STAR_DECEL_LOG_STRENGTH * progress) /
      Math.log1p(STAR_DECEL_LOG_STRENGTH);
    return STAR_SPEED_START + (STAR_SPEED_END - STAR_SPEED_START) * normalizedDecay;
  }

  function settlingScale(progress) {
    var finalScale = 0.78;
    var oversizedScale = finalScale * 1.15;
    var bounceLowScale = finalScale * 0.93;
    var bounceHighScale = finalScale * 1.06;
    if (progress <= 0.42) return interpolate(oversizedScale, bounceLowScale, progress / 0.42);
    if (progress <= 0.72) return interpolate(bounceLowScale, bounceHighScale, (progress - 0.42) / 0.30);
    return interpolate(bounceHighScale, finalScale, (progress - 0.72) / 0.28);
  }

  function setOpacity(element, value) {
    if (element) element.setAttribute('opacity', value.toFixed(4));
  }

  function startHtmlLaunchSplash(onComplete) {
    if (window._directSmartHubLaunch) return false;

    var overlay = document.getElementById('html-launch-splash');
    var stage = document.getElementById('html-launch-splash-stage');
    var canvas = document.getElementById('html-launch-splash-stars');
    if (!overlay || !stage || !canvas) {
      // No splash animation will run, so reveal the normal theme background immediately.
      document.documentElement.classList.add('normal-launch-background-ready');
      if (typeof onComplete === 'function') onComplete();
      return false;
    }

    window._normalLaunchSplashActive = true;
    window._normalLaunchSplashFinished = false;

    function resizeStage() {
      var viewportWidth = window.innerWidth || FRAME_WIDTH;
      var viewportHeight = window.innerHeight || FRAME_HEIGHT;
      var scale = Math.min(viewportWidth / FRAME_WIDTH, viewportHeight / FRAME_HEIGHT);
      stage.style.width = (FRAME_WIDTH * scale) + 'px';
      stage.style.height = (FRAME_HEIGHT * scale) + 'px';
    }

    resizeStage();
    window.addEventListener('resize', resizeStage);

    var starField = null;
    try {
      if (window.ThreeStarfield && window.THREE) {
        starField = window.ThreeStarfield.create(canvas, {
          count: 1800, spread: 60, pointSize: 0.15, farBrightness: 0.5,
          width: FRAME_WIDTH, height: FRAME_HEIGHT, centerX: LOGO_CENTER_X,
          centerY: LOGO_CENTER_Y, background: 0x000007, antialias: true
        });
      } else {
        console.warn('[launch_splash.js] Three.js starfield is unavailable.');
      }
    } catch (error) {
      console.warn('[launch_splash.js] Could not initialize the Three.js starfield:', error);
    }

 
    // Logo is rendered as part of the existing starfield WebGL frame.
    var logoScene = new THREE.Scene();
    var logoCamera = new THREE.OrthographicCamera(0, FRAME_WIDTH, 0, FRAME_HEIGHT, 0.1, 100);
    logoCamera.position.z = 10;
    var logoGroup = new THREE.Group();
    logoScene.add(logoGroup);
    var circleMaterial = new THREE.MeshBasicMaterial({
      color: 0x565c64, transparent: true, opacity: 0,
      side: THREE.DoubleSide, depthWrite: false, depthTest: false
    });
    var backgroundCircle = new THREE.Mesh(
      new THREE.CircleGeometry(128, 128), circleMaterial);
    backgroundCircle.position.set(0, 0, 0);
    backgroundCircle.renderOrder = 0;
    logoGroup.add(backgroundCircle);

    var sectorMaterials = [];
    for (var sectorIndex = 0; sectorIndex < 8; sectorIndex++) {
      // Match the SVG path exactly: M124 32 A96 96 0 0 0 62.95 57.29 L124 118.34 Z
      var sectorShape = new THREE.Shape();
      sectorShape.moveTo(124 - 128, 32 - 128);
      sectorShape.absarc(0, 0, 96,
        Math.atan2(32 - 128, 124 - 128),
        Math.atan2(57.29 - 128, 62.95 - 128), true);
      sectorShape.lineTo(124 - 128, 118.34 - 128);
      sectorShape.closePath();
      var sectorGeometry = new THREE.ShapeGeometry(sectorShape, 48);
      var sectorMaterial = new THREE.MeshBasicMaterial({
        color: 0xffffff, transparent: true, opacity: 0,
        side: THREE.DoubleSide, depthWrite: false, depthTest: false
      });
      var sector = new THREE.Mesh(sectorGeometry, sectorMaterial);
      sector.rotation.z = sectorIndex * Math.PI / 4;
      sector.position.set(0, 0, 0.1 + sectorIndex * 0.001);
      sector.renderOrder = 1 + sectorIndex;
      logoGroup.add(sector);
      sectorMaterials.push(sectorMaterial);
    }

    function makeCanvasTexture(width, height, draw) {
      var textureCanvas = document.createElement('canvas');
      var textureScale = DESIGN_SCALE * (window.MoonlightUiRenderResolution
        ? window.MoonlightUiRenderResolution.getPixelRatio() : 1);
      textureCanvas.width = Math.max(1, Math.round(width * textureScale));
      textureCanvas.height = Math.max(1, Math.round(height * textureScale));
      var textureContext = textureCanvas.getContext('2d');
      textureContext.scale(textureScale, textureScale);
      draw(textureContext);
      var texture = new THREE.CanvasTexture(textureCanvas);
      texture.minFilter = THREE.LinearFilter;
      texture.magFilter = THREE.LinearFilter;
      // The logo camera reverses screen-space Y; keep canvas artwork upright.
      texture.flipY = false;
      texture.generateMipmaps = false;
      return texture;
    }

    var appNameTexture = makeCanvasTexture(1024, 128, function(context) {
      context.clearRect(0, 0, 1024, 128);
      context.fillStyle = '#f5f5f5';
      context.textAlign = 'center';
      context.textBaseline = 'alphabetic';
      context.font = '108px "DejaVu Sans", sans-serif';
      context.fillText('Moonlight', 512, 104);
    });
    var appNameMaterial = new THREE.MeshBasicMaterial({
      map: appNameTexture, transparent: true, opacity: 0,
      side: THREE.DoubleSide, depthWrite: false, depthTest: false
    });
    var appNameMesh = new THREE.Mesh(new THREE.PlaneGeometry(512, 64), appNameMaterial);
    // Keep the SVG's original text baseline at y=485 after correcting texture orientation.
    appNameMesh.position.set(640 * DESIGN_SCALE, 465 * DESIGN_SCALE, 2);
    appNameMesh.scale.set(DESIGN_SCALE, DESIGN_SCALE, 1);
    appNameMesh.renderOrder = 20;
    logoScene.add(appNameMesh);

    var dolbyTexture = makeCanvasTexture(96, 96, function(context) {
      var path = new Path2D('M1 3.5H23V20.3H1Z M4.2 6.5166v10.9668h1.6172c3.0212 0 5.4847-2.4622 5.4847-5.4834s-2.4635-5.4834-5.4847-5.4834H4.2z M18.1828 6.5166c-3.0212 0-5.4847 2.4622-5.4847 5.4834s2.4635 5.4847 5.4847 5.4847H19.8V6.5166h-1.6172z');
      context.translate(48, 48);
      context.scale(2.2, 2.2);
      context.translate(-12, -12);
      context.translate(0, 3.7);
      context.fillStyle = '#fff';
      context.fill(path, 'evenodd');
    });
    var dolbyMaterial = new THREE.MeshBasicMaterial({
      map: dolbyTexture, transparent: true, opacity: 0,
      side: THREE.DoubleSide, depthWrite: false, depthTest: false
    });
    var dolbyMesh = new THREE.Mesh(new THREE.PlaneGeometry(96, 96), dolbyMaterial);
    dolbyMesh.position.set(640 * DESIGN_SCALE, 540 * DESIGN_SCALE, 3);
    dolbyMesh.scale.set(DESIGN_SCALE, DESIGN_SCALE, 1);
    dolbyMesh.renderOrder = 21;
    logoScene.add(dolbyMesh);

    function releaseLogoResources() {
      logoScene.traverse(function(object) {
        if (object.geometry && typeof object.geometry.dispose === 'function') {
          object.geometry.dispose();
        }
        if (object.material) {
          var materials = Array.isArray(object.material) ? object.material : [object.material];
          materials.forEach(function(material) {
            if (material.map && typeof material.map.dispose === 'function') material.map.dispose();
            if (typeof material.dispose === 'function') material.dispose();
          });
        }
      });
    }

    function releaseSplashStarfield() {
      if (!starField) return;
      starField.dispose();
      starField = null;
    }

    function drawLogoFrame(frameNumber) {
      var scale;
      var fade;
      if (frameNumber < SECTOR_PHASE_FRAMES) {
        scale = 0.78 * 1.15;
        fade = 0.0;
      } else {
        var settleFrame = frameNumber - SECTOR_PHASE_FRAMES;
        var progress = Math.min(1.0, (settleFrame + 1) / SETTLE_FRAMES);
        scale = settlingScale(progress);
        fade = progress;
      }
      logoGroup.position.set(LOGO_CENTER_X, LOGO_CENTER_Y, 0);
      logoGroup.scale.set(scale * DESIGN_SCALE, scale * DESIGN_SCALE, 1);
      circleMaterial.opacity = fade;
      appNameMaterial.opacity = fade;
      var dolbyOpacity = 0.0;
      if (frameNumber >= DOLBY_LOGO_FADE_START_FRAME) {
        var dolbyProgress = Math.min(1.0,
          (frameNumber - DOLBY_LOGO_FADE_START_FRAME + 1) / DOLBY_LOGO_FADE_IN_FRAMES);
        dolbyOpacity = smoothstep(dolbyProgress);
      }
      dolbyMaterial.opacity = dolbyOpacity;
      for (var i = 0; i < sectorMaterials.length; i++) {
        var sectorStartFrame = i * SECTOR_INTERVAL_FRAMES;
        sectorMaterials[i].opacity = frameNumber < sectorStartFrame ? 0.0 :
          Math.min(1.0, (frameNumber - sectorStartFrame + 1) / SECTOR_FADE_FRAMES);
      }
    }

    var lastRenderedFrame = -1;
    var splashPerformance = {
      renderedFrames: 0,
      firstFrameAt: 0,
      lastFrameAt: 0,
      previousFrameAt: 0,
      totalFrameIntervalMs: 0,
      maxFrameIntervalMs: 0,
      framesOver16_67Ms: 0,
      framesOver25Ms: 0,
      framesOver33_33Ms: 0,
      updateTotalMs: 0,
      updateMaxMs: 0,
      updateSamples: 0,
      drawTotalMs: 0,
      drawMaxMs: 0,
      logoTotalMs: 0,
      logoMaxMs: 0,
      threeFrames: 0
    };

    function recordSplashPhase(totalKey, maxKey, duration) {
      splashPerformance[totalKey] += duration;
      if (duration > splashPerformance[maxKey]) {
        splashPerformance[maxKey] = duration;
      }
    }

    function logSplashPerformance() {
      var metrics = splashPerformance;
      var measuredDurationMs = metrics.firstFrameAt && metrics.lastFrameAt > metrics.firstFrameAt
        ? metrics.lastFrameAt - metrics.firstFrameAt : 0;
      var intervalCount = Math.max(0, metrics.renderedFrames - 1);
      var effectiveFps = measuredDurationMs > 0
        ? intervalCount * 1000 / measuredDurationMs : 0;
      var averageIntervalMs = intervalCount > 0
        ? metrics.totalFrameIntervalMs / intervalCount : 0;
      var averageUpdateMs = metrics.updateSamples > 0
        ? metrics.updateTotalMs / metrics.updateSamples : 0;
      var renderer = metrics.threeFrames ? 'three-r134' : 'three-unavailable';

      console.log(
        '[launch_splash.js] Performance:' +
        ' renderer=' + renderer +
        ' effectiveFps=' + effectiveFps.toFixed(2) +
        ' renderedFrames=' + metrics.renderedFrames +
        ' measuredDurationMs=' + measuredDurationMs.toFixed(2) +
        ' avgFrameIntervalMs=' + averageIntervalMs.toFixed(2) +
        ' maxFrameIntervalMs=' + metrics.maxFrameIntervalMs.toFixed(2) +
        ' framesOver16_67ms=' + metrics.framesOver16_67Ms +
        ' framesOver25ms=' + metrics.framesOver25Ms +
        ' framesOver33_33ms=' + metrics.framesOver33_33Ms +
        ' avgUpdateMs=' + averageUpdateMs.toFixed(3) +
        ' maxUpdateMs=' + metrics.updateMaxMs.toFixed(3) +
        ' avgDrawMs=' + (metrics.renderedFrames
          ? metrics.drawTotalMs / metrics.renderedFrames : 0).toFixed(3) +
        ' maxDrawMs=' + metrics.drawMaxMs.toFixed(3) +
        ' avgLogoMs=' + (metrics.renderedFrames
          ? metrics.logoTotalMs / metrics.renderedFrames : 0).toFixed(3) +
        ' maxLogoMs=' + metrics.logoMaxMs.toFixed(3) +
        ' threeFrames=' + metrics.threeFrames
      );
    }

    function renderThroughFrame(targetFrame) {
      targetFrame = Math.min(TOTAL_FRAMES - 1, targetFrame);
      var frameStartedAt = nowMilliseconds();

      if (splashPerformance.previousFrameAt > 0) {
        var frameInterval = frameStartedAt - splashPerformance.previousFrameAt;
        splashPerformance.totalFrameIntervalMs += frameInterval;
        if (frameInterval > splashPerformance.maxFrameIntervalMs) {
          splashPerformance.maxFrameIntervalMs = frameInterval;
        }
        if (frameInterval > 16.67) splashPerformance.framesOver16_67Ms++;
        if (frameInterval > 25) splashPerformance.framesOver25Ms++;
        if (frameInterval > 33.33) splashPerformance.framesOver33_33Ms++;
      } else {
        splashPerformance.firstFrameAt = frameStartedAt;
      }
      splashPerformance.previousFrameAt = frameStartedAt;
      splashPerformance.lastFrameAt = frameStartedAt;
      splashPerformance.renderedFrames++;

      // Advance the simulation once per displayed frame. Catch-up loops after a
      // delayed frame create bursts of thousands of updates and visible stutter.
      if (targetFrame > lastRenderedFrame) {
        // Advance in elapsed seconds so dropped frames do not slow the starfield.
        var elapsedFrames = lastRenderedFrame < 0 ? 1 : targetFrame - lastRenderedFrame;
        var updateStartedAt = nowMilliseconds();
        if (starField) {
          starField.setSpeed(starSpeedForFrame(targetFrame));
          starField.update(elapsedFrames / FPS);
        }
        var updateDuration = nowMilliseconds() - updateStartedAt;
        splashPerformance.updateSamples++;
        recordSplashPhase('updateTotalMs', 'updateMaxMs', updateDuration);
      }
      lastRenderedFrame = targetFrame;

      var currentSpeed = targetFrame < ANIMATED_FRAME_COUNT
        ? starSpeedForFrame(targetFrame) : 0.0;
      var drawStartedAt = nowMilliseconds();
      if (starField) starField.setSpeed(currentSpeed);
      var logoStartedAt = nowMilliseconds();
      drawLogoFrame(targetFrame);
      recordSplashPhase('logoTotalMs', 'logoMaxMs', nowMilliseconds() - logoStartedAt);
      if (starField) {
        var renderStartedAt = nowMilliseconds();
        starField.renderWithOverlay(logoScene, logoCamera);
        recordSplashPhase('drawTotalMs', 'drawMaxMs', nowMilliseconds() - renderStartedAt);
        splashPerformance.threeFrames++;
      }
    }

    var audioPlayback = null;
    var durationMs = TOTAL_FRAMES * 1000 / FPS;
    var requestFrame = typeof window.requestAnimationFrame === 'function'
      ? function(callback) { window.requestAnimationFrame(callback); }
      : function(callback) {
        window.setTimeout(function() {
          callback(window.performance && typeof window.performance.now === 'function'
            ? window.performance.now() : Date.now());
        }, 1000 / FPS);
      };
    var animationStarted = false;
    var animationStartAudioTime = 0;
    var audioContext = null;
    var silentFallbackStartTime = 0;
    var usingAudioClock = false;

    function nowMilliseconds() {
      return window.performance && typeof window.performance.now === 'function'
        ? window.performance.now() : Date.now();
    }

    var startupHandoffStarted = false;
    var splashFadeStarted = false;
    var splashFadeCompleted = false;

    function finishSplash() {
      if (startupHandoffStarted) return;
      startupHandoffStarted = true;
      if (audioPlayback && audioPlayback.source) {
        try { audioPlayback.source.stop(); } catch (error) {}
      }

      // Emit one compact summary; never log synchronously on every animation frame.
      logSplashPerformance();

      // Start normal initialization while the final starfield remains visible.
      // Keep the splash opaque until the real UI layer has begun appearing below it.
      window._normalLaunchSplashFinished = true;
      if (typeof onComplete === 'function') onComplete();
      waitForUiReveal();
    }

    var splashFadeFallbackTimer = 0;

    function completeSplashFade() {
      if (splashFadeCompleted) return;
      splashFadeCompleted = true;
      if (splashFadeFallbackTimer) {
        window.clearTimeout(splashFadeFallbackTimer);
        splashFadeFallbackTimer = 0;
      }
      overlay.removeEventListener('transitionend', handleSplashFadeTransitionEnd, false);
      overlay.classList.remove('is-active');
      overlay.style.opacity = '';
      overlay.style.transition = '';
      window.removeEventListener('resize', resizeStage);

      // Release logo resources before the shared renderer and canvas are destroyed.
      releaseLogoResources();
      releaseSplashStarfield();
      if (overlay.parentNode) overlay.parentNode.removeChild(overlay);
      window._normalLaunchSplashActive = false;
    }

    function handleSplashFadeTransitionEnd(event) {
      if (event.target !== overlay || event.propertyName !== 'opacity') return;
      completeSplashFade();
    }

    function beginSplashFade() {
      if (splashFadeStarted) return;
      splashFadeStarted = true;

      // Let the UI's own opacity transition begin before fading the splash away.
      requestFrame(function() {
        requestFrame(function() {
          // Restore the theme background in the same frame that starts the splash fadeout.
          document.documentElement.classList.add('normal-launch-background-ready');
          overlay.addEventListener('transitionend', handleSplashFadeTransitionEnd, false);
          overlay.style.transition = 'opacity 500ms ease-in-out';
          overlay.style.opacity = '0';

          // Safety net for engines that fail to dispatch transitionend (for
          // example, if the transition is interrupted or reduced to zero).
          // This is longer than the declared 500ms transition, never shorter.
          splashFadeFallbackTimer = window.setTimeout(completeSplashFade, 650);
        });
      });
    }

    function waitForUiReveal() {
      var mainUi = document.getElementById('main-ui-layer');

      var lastHandoffFrameAt = 0;
      function waitFrame() {
        if (splashFadeCompleted) return;

        // Continue the low-speed starfield while startup runs and throughout
        // the crossfade, scaling movement to elapsed time at the 60 Hz baseline.
        var handoffFrameAt = nowMilliseconds();
        var elapsedFrames = lastHandoffFrameAt > 0
          ? Math.max(0, (handoffFrameAt - lastHandoffFrameAt) * FPS / 1000)
          : 1;
        lastHandoffFrameAt = handoffFrameAt;
        if (starField) {
          starField.setSpeed(STAR_HOLD_SPEED);
          starField.update(elapsedFrames / FPS);
          drawLogoFrame(TOTAL_FRAMES - 1);
          starField.renderWithOverlay(logoScene, logoCamera);
        }

        if (mainUi && !mainUi.classList.contains('ui-inactive') &&
            getComputedStyle(mainUi).display !== 'none') {
          beginSplashFade();
        }
        requestFrame(waitFrame);
      }

      requestFrame(waitFrame);
    }

    function animationFrame() {
      if (!animationStarted) return;

      var elapsed = usingAudioClock && audioContext
        ? Math.max(0, (audioContext.currentTime - animationStartAudioTime) * 1000)
        : Math.max(0, nowMilliseconds() - silentFallbackStartTime);

      if (elapsed >= durationMs) {
        renderThroughFrame(TOTAL_FRAMES - 1);
        finishSplash();
        return;
      }

      var targetFrame = Math.floor(elapsed * FPS / 1000);
      if (targetFrame > lastRenderedFrame) renderThroughFrame(targetFrame);
      requestFrame(animationFrame);
    }

    function beginAnimation(playback) {
      if (animationStarted) return;
      animationStarted = true;
      audioPlayback = playback || null;
      usingAudioClock = !!(playback && playback.context);
      audioContext = usingAudioClock ? playback.context : null;
      if (usingAudioClock) {
        animationStartAudioTime = playback.startTime;
        // The shortened visual presentation owns the hand-off time; the shared
        // splash sound is stopped when this duration completes.
      } else {
        silentFallbackStartTime = nowMilliseconds();
      }
      renderThroughFrame(0);
      requestFrame(animationFrame);
    }

    function showPreparedStarfield() {
      // The audio context and decoded sound are prepared before exposing this frame.
      if (starField) starField.setSpeed(0);
      drawLogoFrame(-1);
      if (starField) starField.renderWithOverlay(logoScene, logoCamera);
      overlay.classList.add('is-active');
    }

    function startPreparedPresentation() {
      var playback = null;
      try {
        if (typeof window.playLaunchSplashSound === 'function') {
          playback = window.playLaunchSplashSound();
        }
      } catch (error) {
        console.warn('[launch_splash.js] Could not start the launch sound in the shared audio context:', error);
      }

      showPreparedStarfield();
      beginAnimation(playback);
    }

    function startSilentFallback(error) {
      console.warn('[launch_splash.js] Shared launch audio could not be prepared:', error);
      startPreparedPresentation();
    }

    // Reuse the navigation UI's AudioContext. Fetching and decoding happen while
    // the screen remains black; neither the splash nor normal UI startup is exposed
    // until the shared audio engine reports that it is ready.
    if (typeof window.prepareLaunchSplashAudio === 'function') {
      Promise.resolve().then(function() {
        return window.prepareLaunchSplashAudio();
      }).then(function() {
        startPreparedPresentation();
      }).catch(startSilentFallback);
    } else {
      startSilentFallback(new Error('Shared navigation audio engine is unavailable.'));
    }
    return true;
  }

  window.startHtmlLaunchSplash = startHtmlLaunchSplash;
  window._normalLaunchSplashActive = false;
  window._normalLaunchSplashFinished = false;
})();