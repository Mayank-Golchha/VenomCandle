//  npm run pack

// electron/main.js
// ------------------------------------------------------------------
// VenomCandle — Electron main process
//
// Strategy
// --------
// 1. Spawn the C++ TradingEngine.exe as a child process.
// 2. Watch its stdout for the "[HTTP] http://localhost:<port>" line
//    to confirm the server is ready (avoids a fixed sleep).
// 3. Open a BrowserWindow that loads http://localhost:<port>.
//    The renderer is the *exact* frontend.html served by the C++
//    server — nothing is duplicated or re-served.
//
// DEV mode  (npm start)
// ---------------------
//   exe    → E:\VenomCandle\build\TradingEngine.exe
//   cwd    → E:\VenomCandle\build\
//   C++ frontendRoot() walks up from build\ → finds project root
//             (has both src\server.cpp and frontend.html) ✓
//
// PACKAGED mode  (after npm run dist / npm run pack)
// --------------------------------------------------
//   exe    → <install>\resources\backend\TradingEngine.exe
//   cwd    → <install>\resources\frontend\
//   C++ frontendRoot() does NOT find src\server.cpp anywhere in the
//   ancestor chain → falls back to std::filesystem::current_path()
//   which equals our cwd → finds all frontend files there ✓
//   libfyers-api-c.dll lives beside TradingEngine.exe so Windows
//   loader finds it automatically (same-directory DLL rule) ✓
//
// WebSocket
// ---------
//   app.js: `${scheme}://${location.host}${CONFIG.websocketPath}`
//   location.host == "localhost:8080" → WS connects directly to the
//   C++ server. No proxy, no relay.
// ------------------------------------------------------------------

'use strict';

const { app, BrowserWindow, dialog, shell, ipcMain, safeStorage } = require('electron');
const { Menu } = require('electron');
const { spawn } = require('child_process');
const http = require('http');
const crypto = require('crypto');
const path  = require('path');
const fs    = require('fs');
const { pathToFileURL } = require('url');

// Suppress Electron's generated File/Edit/View menu before any windows open.
Menu.setApplicationMenu(null);

// Keep Windows taskbar grouping and notifications associated with the
// VenomCandle executable and its branded shortcut.
if (process.platform === 'win32') {
  app.setAppUserModelId('com.venomcandle.tradingengine');
}

// ── Configuration ────────────────────────────────────────────────────
// Port that the C++ server listens on (HTTP_PORT in include/config.h).
const BACKEND_PORT = 8080;

// How long (ms) to wait for "[HTTP]" before falling back to the
// default port and continuing anyway.
const BACKEND_START_TIMEOUT_MS = 20000;
const SPLASH_MIN_DURATION_MS = 3500;
const FIREBASE_CONFIG = {
  apiKey: 'AIzaSyDev9KSuATQ5EBSGhHGvjhu9p4_L0hrk14',
  authDomain: 'venomcandle-c0c06.firebaseapp.com',
  projectId: 'venomcandle-c0c06',
  storageBucket: 'venomcandle-c0c06.firebasestorage.app',
  messagingSenderId: '938109745982',
  appId: '1:938109745982:web:70bf9b75b28ff05a6a8a6f',
  measurementId: 'G-5J3C7PJL0Y',
};

// ── State ─────────────────────────────────────────────────────────────
let backendProcess = null;
let mainWindow     = null;
let brokerWindow   = null;
let splashWindow   = null;
let splashShownAt  = 0;
let tradingPageReady = false;
let acceptedConnection = null;
let firebaseSession = null;
let firebaseRefreshTimer = null;

function firebaseSessionPath() {
  return path.join(app.getPath('userData'), 'firebase-session.bin');
}

function persistFirebaseSession(session) {
  if (!safeStorage.isEncryptionAvailable()) throw new Error('Secure token storage is unavailable on this computer.');
  const encrypted = safeStorage.encryptString(JSON.stringify(session));
  fs.writeFileSync(firebaseSessionPath(), encrypted);
}

function clearPersistedFirebaseSession() {
  try { fs.unlinkSync(firebaseSessionPath()); } catch (error) {
    if (error.code !== 'ENOENT') console.warn('[electron] Could not clear saved Firebase session:', error.message);
  }
}

function publishFirebaseBearerToken() {
  if (!firebaseSession?.idToken || !backendProcess?.stdin?.writable) return;
  backendProcess.stdin.write(`FIREBASE_BEARER_TOKEN ${firebaseSession.idToken}\n`);
}

function scheduleFirebaseRefresh() {
  clearTimeout(firebaseRefreshTimer);
  if (!firebaseSession?.expiresAt) return;
  const delay = Math.max(1000, firebaseSession.expiresAt - Date.now() - 5 * 60 * 1000);
  firebaseRefreshTimer = setTimeout(() => refreshFirebaseSession(true).catch(error => {
    console.error('[electron] Firebase token refresh failed:', error.message);
    if (firebaseSession?.expiresAt > Date.now()) {
      firebaseRefreshTimer = setTimeout(() => refreshFirebaseSession(true).catch(() => {
        firebaseSession = null;
        clearPersistedFirebaseSession();
        brokerWindow?.webContents.send('venom:firebase-auth-expired');
      }), 30 * 1000);
      firebaseRefreshTimer.unref?.();
    } else {
      firebaseSession = null;
      clearPersistedFirebaseSession();
      brokerWindow?.webContents.send('venom:firebase-auth-expired');
    }
  }), delay);
  firebaseRefreshTimer.unref?.();
}

async function refreshFirebaseSession(force = false) {
  if (!firebaseSession?.refreshToken) return null;
  if (!force && firebaseSession.expiresAt > Date.now() + 5 * 60 * 1000) {
    publishFirebaseBearerToken();
    scheduleFirebaseRefresh();
    return firebaseSession;
  }
  const response = await fetch(`https://securetoken.googleapis.com/v1/token?key=${FIREBASE_CONFIG.apiKey}`, {
    method: 'POST',
    headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
    body: new URLSearchParams({ grant_type: 'refresh_token', refresh_token: firebaseSession.refreshToken }),
  });
  const result = await response.json();
  if (!response.ok || !result.id_token) throw new Error(result.error?.message || 'Firebase could not renew the sign-in. Please sign in again.');
  firebaseSession = {
    idToken: result.id_token,
    refreshToken: result.refresh_token || firebaseSession.refreshToken,
    expiresAt: Date.now() + Number(result.expires_in || 3600) * 1000,
    email: firebaseSession.email || '',
  };
  persistFirebaseSession(firebaseSession);
  publishFirebaseBearerToken();
  scheduleFirebaseRefresh();
  return firebaseSession;
}

async function restoreFirebaseSession() {
  try {
    if (!safeStorage.isEncryptionAvailable()) return null;
    const encrypted = fs.readFileSync(firebaseSessionPath());
    firebaseSession = JSON.parse(safeStorage.decryptString(encrypted));
    return await refreshFirebaseSession(false);
  } catch (error) {
    if (firebaseSession?.expiresAt > Date.now()) {
      console.warn('[electron] Could not refresh Firebase token yet; retaining current token until expiry.');
      publishFirebaseBearerToken();
      firebaseRefreshTimer = setTimeout(() => refreshFirebaseSession(true).catch(() => {
        firebaseSession = null;
        clearPersistedFirebaseSession();
        brokerWindow?.webContents.send('venom:firebase-auth-expired');
      }), 30 * 1000);
      firebaseRefreshTimer.unref?.();
      return firebaseSession;
    }
    firebaseSession = null;
    if (error.code !== 'ENOENT') console.warn('[electron] Saved Firebase session needs a new sign-in:', error.message);
    clearPersistedFirebaseSession();
    return null;
  }
}

function startGoogleOAuth() {
  return new Promise((resolve, reject) => {
    const state = crypto.randomBytes(24).toString('hex');
    let finished = false;
    let timeout;
    const finish = (error, value) => {
      if (finished) return;
      finished = true;
      clearTimeout(timeout);
      server.close();
      if (error) reject(error);
      else resolve(value);
    };
    const server = http.createServer(async (request, response) => {
      const url = new URL(request.url, 'http://localhost');
      if (request.method === 'GET' && url.pathname === '/google-auth') {
        try {
          const page = fs.readFileSync(path.join(__dirname, 'google-auth.html'), 'utf8')
            .replace('__FIREBASE_CONFIG__', JSON.stringify(FIREBASE_CONFIG));
          response.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Cache-Control': 'no-store' }).end(page);
        } catch (error) {
          response.writeHead(500).end('Could not load the sign-in page. Return to VenomCandle and try again.');
          finish(error);
        }
        return;
      }
      if (request.method !== 'POST' || url.pathname !== '/session') {
        response.writeHead(404).end();
        return;
      }
      const expectedOrigin = `http://localhost:${server.address()?.port}`;
      if (request.headers.origin !== expectedOrigin) {
        response.writeHead(403).end('Unexpected sign-in origin.');
        return;
      }
      try {
        const chunks = [];
        let bodySize = 0;
        for await (const chunk of request) {
          bodySize += chunk.length;
          if (bodySize > 64 * 1024) throw new Error('Sign-in response was too large.');
          chunks.push(chunk);
        }
        const payload = JSON.parse(Buffer.concat(chunks).toString('utf8'));
        if (payload.state !== state) throw new Error('Sign-in state did not match. Please try again.');
        if (typeof payload.idToken !== 'string' || !payload.idToken ||
            typeof payload.refreshToken !== 'string' || !payload.refreshToken ||
            !Number.isFinite(payload.expiresAt) || payload.expiresAt <= Date.now()) {
          throw new Error('Firebase did not return a valid sign-in session.');
        }
        firebaseSession = {
          idToken: payload.idToken,
          refreshToken: payload.refreshToken,
          expiresAt: payload.expiresAt,
          email: typeof payload.email === 'string' ? payload.email : '',
        };
        persistFirebaseSession(firebaseSession);
        publishFirebaseBearerToken();
        scheduleFirebaseRefresh();
        response.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' })
          .end(JSON.stringify({ ok: true }));
        finish(null, { email: firebaseSession.email });
      } catch (error) {
        response.writeHead(400, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' })
          .end(JSON.stringify({ ok: false, error: error.message }));
        finish(error);
      }
    });
    server.on('error', error => finish(error));
    server.listen(0, 'localhost', async () => {
      const loginUrl = `http://localhost:${server.address().port}/google-auth#state=${state}`;
      try { await shell.openExternal(loginUrl); }
      catch (error) { finish(error); }
    });
    timeout = setTimeout(() => finish(new Error('Google sign-in timed out. Please try again.')), 5 * 60 * 1000);
    timeout.unref?.();
  });
}

// ── Path helpers — DEV vs PACKAGED ────────────────────────────────────

/**
 * Returns the absolute path to TradingEngine.exe.
 * In packaged mode the exe is bundled inside resources/backend/.
 * In dev mode it is looked up in build/ relative to the repo root.
 */
function resolveExe() {
  if (app.isPackaged) {
    return path.join(process.resourcesPath, 'backend', 'TradingEngine.exe');
  }

  // Dev: repo root is one level above the electron/ folder.
  const repoRoot = path.resolve(__dirname, '..');
  const candidates = [
    path.join(repoRoot, 'build', 'TradingEngine.exe'),
    path.join(__dirname, 'TradingEngine.exe'),   // packaged-without-installer fallback
  ];
  for (const candidate of candidates) {
    if (fs.existsSync(candidate)) return candidate;
  }
  return null;
}

/**
 * Returns the working directory to use when spawning TradingEngine.exe.
 *
 * In DEV mode the exe sits in build\, whose parent is the project root
 * that contains both frontend.html and src\server.cpp. The C++ server's
 * frontendRoot() therefore finds the project root automatically.
 *
 * In PACKAGED mode frontendRoot() will not find src\server.cpp in any
 * ancestor of resources\backend\, so it falls back to
 * std::filesystem::current_path(). We set that to resources\frontend\
 * (where electron-builder put every web file) so readFrontendFile()
 * resolves correctly.
 */
function getBackendCwd(exePath) {
  if (app.isPackaged) {
    return path.join(process.resourcesPath, 'frontend');
  }
  return path.dirname(exePath); // build\
}

// Show immediate feedback while Chromium and the local C++ server start.
function createSplashWindow() {
  splashShownAt = Date.now();
  const backgroundPath = app.isPackaged
    ? path.join(process.resourcesPath, 'frontend', 'images', 'appImages', 'appStartupBackground.jpg')
    : path.join(__dirname, '..', 'images', 'appImages', 'appStartupBackground.jpg');
  const logoPath = app.isPackaged
    ? path.join(process.resourcesPath, 'frontend', 'images', 'appImages', 'venom-candle-128.png')
    : path.join(__dirname, '..', 'images', 'appImages', 'venom-candle-128.png');
  const startupSoundPath = app.isPackaged
    ? path.join(process.resourcesPath, 'frontend', 'assets', 'appStartupSound.mp3')
    : path.join(__dirname, '..', 'assets', 'appStartupSound.mp3');
  splashWindow = new BrowserWindow({
    width: 460,
    height: 300,
    resizable: false,
    maximizable: false,
    minimizable: false,
    show: false,
    frame: false,
    transparent: false,
    alwaysOnTop: true,
    backgroundColor: '#070b12',
    title: 'VenomCandle',
    webPreferences: { contextIsolation: true, nodeIntegration: false },
  });

  splashWindow.loadFile(path.join(__dirname, 'splash.html'), {
    query: {
      background: pathToFileURL(backgroundPath).href,
      logo: pathToFileURL(logoPath).href,
      startupSound: pathToFileURL(startupSoundPath).href,
    },
  });
  splashWindow.once('ready-to-show', () => {
    splashShownAt = Date.now();
    splashWindow?.show();
  });
  splashWindow.on('closed', () => { splashWindow = null; });
}

function closeSplashWindow() {
  // Keep the hidden splash renderer alive so its startup audio can finish.
  if (splashWindow && !splashWindow.isDestroyed()) splashWindow.hide();
}

// The broker form is plain HTML/CSS, so load it from disk immediately instead
// of waiting for the native backend's HTTP listener to start.
function createBrokerWindow() {
  const frontendPath = app.isPackaged
    ? path.join(process.resourcesPath, 'frontend', 'frontend.html')
    : path.join(__dirname, '..', 'frontend.html');
  brokerWindow = new BrowserWindow({
    width: 1440,
    height: 900,
    minWidth: 900,
    minHeight: 600,
    title: 'VenomCandle',
    show: false,
    backgroundColor: '#05070b',
    icon: app.isPackaged
      ? path.join(process.resourcesPath, 'frontend', 'images', 'appImages', 'venom-candle.ico')
      : path.join(__dirname, '..', 'images', 'appImages', 'venom-candle.ico'),
    webPreferences: {
      preload: path.join(__dirname, 'preload.js'),
      contextIsolation: true,
      nodeIntegration: false,
    },
  });
  brokerWindow.loadFile(frontendPath);

  // This is deliberately timed from splash display, independent of backend
  // readiness. A submit can wait for the backend in the background.
  const remaining = Math.max(0, SPLASH_MIN_DURATION_MS - (Date.now() - splashShownAt));
  setTimeout(() => {
    if (!brokerWindow || brokerWindow.isDestroyed()) return;
    closeSplashWindow();
    brokerWindow.show();
  }, remaining);
  brokerWindow.on('closed', () => { brokerWindow = null; });
}

// ── Spawn C++ backend ─────────────────────────────────────────────────
/**
 * Spawns TradingEngine.exe and returns a Promise that resolves with
 * the confirmed HTTP port once the server prints:
 *   [HTTP] http://localhost:<port>
 */
function startBackend(exePath) {
  return new Promise((resolve, reject) => {
    const cwd = getBackendCwd(exePath);
    console.log('[electron] Starting backend:', exePath);
    console.log('[electron] Backend cwd:', cwd);

    backendProcess = spawn(exePath, [], {
      cwd,
      stdio: ['pipe', 'pipe', 'inherit'], // token updates go to stdin; stdout announces readiness
      windowsHide: true,
    });

    let resolved = false;
    let readinessTimer = null;
    const clearReadinessTimer = () => {
      if (readinessTimer) {
        clearTimeout(readinessTimer);
        readinessTimer = null;
      }
    };

    backendProcess.on('error', err => {
      clearReadinessTimer();
      reject(new Error(`Failed to start TradingEngine.exe:\n${err.message}`));
    });

    backendProcess.on('exit', (code, signal) => {
      if (!resolved) {
        clearReadinessTimer();
        reject(new Error(
          `TradingEngine.exe exited before the server was ready\n` +
          `(code=${code}, signal=${signal}).\n\n` +
          `Make sure the C++ project has been built:\n` +
          `  cmake --build build --config Release`
        ));
      } else if (mainWindow && !mainWindow.isDestroyed()) {
        // Backend died after the window was open — log to DevTools.
        mainWindow.webContents
          .executeJavaScript(`console.error('[VenomCandle] Backend exited (code=${code})')`)
          .catch(() => {});
      }
    });

    let stdoutBuffer = '';

    backendProcess.stdout.on('data', chunk => {
      process.stdout.write(chunk); // mirror to Electron console
      stdoutBuffer += chunk.toString();

      // Ready signal: [HTTP] http://localhost:8080
      const match = stdoutBuffer.match(/\[HTTP\]\s+http:\/\/localhost:(\d+)/);
      if (match && !resolved) {
        resolved = true;
        clearReadinessTimer();
        resolve(parseInt(match[1], 10));
      }
    });

    // Safety-net timeout — use the compiled-in default port.
    readinessTimer = setTimeout(() => {
      readinessTimer = null;
      if (!resolved) {
        console.warn(
          '[electron] Timed out waiting for [HTTP] line;',
          'falling back to default port', BACKEND_PORT
        );
        resolved = true;
        resolve(BACKEND_PORT);
      }
    }, BACKEND_START_TIMEOUT_MS);
    // The timeout is only a fallback; it should not keep Electron alive
    // after the user closes the app while the backend is still starting.
    readinessTimer.unref?.();
  });
}

// ── Create Electron window ────────────────────────────────────────────
function createWindow(port) {
  if (mainWindow && !mainWindow.isDestroyed()) return;
  mainWindow = new BrowserWindow({
    width:     1440,
    height:    900,
    minWidth:  900,
    minHeight: 600,
    title:     'VenomCandle',
    show:      false,
    backgroundColor: '#070b12',
    icon:      app.isPackaged
      ? path.join(process.resourcesPath, 'frontend', 'images', 'appImages', 'venom-candle.ico')
      : path.join(__dirname, '..', 'images', 'appImages', 'venom-candle.ico'),
    webPreferences: {
      preload:           path.join(__dirname, 'preload.js'),
      contextIsolation:  true,
      nodeIntegration:   false,
      // webSecurity: true  ← default; kept enabled intentionally.
      // External ES modules (Vela from esm.sh) are fetched by Chromium
      // just as they would be in a normal browser tab.
    },
  });

  const url = `http://localhost:${port}`;
  console.log('[electron] Loading:', url);
  // TEMPORARY: expose Chromium DevTools while diagnosing the chart's loading
  // failure. F12 or Ctrl+Shift+I can toggle it after startup.
  mainWindow.webContents.on('before-input-event', (event, input) => {
    const key = String(input.key || '').toLowerCase();
    const opensInspector = key === 'f12' ||
      (key === 'i' && input.control && input.shift);
    if (opensInspector && input.type === 'keyDown') {
      event.preventDefault();
      if (mainWindow?.webContents.isDevToolsOpened()) mainWindow.webContents.closeDevTools();
      else mainWindow?.webContents.openDevTools({ mode: 'detach' });
    }
  });
  mainWindow.webContents.on('console-message', (_event, level, message, line, source) => {
    const label = level >= 2 ? 'error' : 'console';
    console.log(`[renderer:${label}] ${message} (${source}:${line})`);
  });
  mainWindow.webContents.on('did-fail-load', (_event, code, description, failedUrl) => {
    console.error(`[renderer:load-error] ${description} (${code}) ${failedUrl}`);
  });
  mainWindow.webContents.on('render-process-gone', (_event, details) => {
    console.error(`[renderer:crashed] ${details.reason} (exit ${details.exitCode})`);
  });
  mainWindow.loadURL(url);
  mainWindow.webContents.once('dom-ready', () => {
    tradingPageReady = true;
    mainWindow?.webContents.openDevTools({ mode: 'detach' });
  });

  // Open external links in the system browser, not a new Electron window.
  mainWindow.webContents.setWindowOpenHandler(({ url: targetUrl }) => {
    if (targetUrl.startsWith('http://localhost')) return { action: 'allow' };
    shell.openExternal(targetUrl);
    return { action: 'deny' };
  });

  mainWindow.on('closed', () => { mainWindow = null; });
}

// Start the native engine as soon as the main process is loaded, in parallel
// with Chromium's app/window initialization. This avoids serializing the two
// expensive startup steps before the broker screen can appear.
const startupExePath = resolveExe();
const startupBackend = startupExePath && fs.existsSync(startupExePath)
  ? startBackend(startupExePath).then(port => ({ port }), error => ({ error }))
  : Promise.resolve(null);

ipcMain.handle('venom:firebase-auth-state', async event => {
  if (event.sender !== brokerWindow?.webContents) throw new Error('Firebase sign-in is only available from the startup window.');
  const session = await restoreFirebaseSession();
  return session ? { signedIn: true, email: session.email } : { signedIn: false };
});

ipcMain.handle('venom:google-login', async event => {
  if (event.sender !== brokerWindow?.webContents) throw new Error('Google sign-in is only available from the startup window.');
  return startGoogleOAuth();
});

ipcMain.handle('venom:connect-broker', async (event, credentials) => {
  if (event.sender !== brokerWindow?.webContents) throw new Error('Broker connection is only available from the startup window.');
  if (!await refreshFirebaseSession(false)) throw new Error('Sign in with Google before connecting your broker.');
  const startupResult = await startupBackend;
  if (!startupResult || startupResult.error) {
    throw new Error(startupResult?.error?.message || 'The local trading engine is not available yet.');
  }
  const { port } = startupResult;
  createWindow(port); // starts chart-module preload before credentials are submitted
  const response = await fetch(`http://localhost:${port}/api/connect`, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(credentials),
  });
  const result = await response.json();
  if (!response.ok || !result.ok) return result;
  acceptedConnection = result;
  return result;
});

ipcMain.on('venom:open-trading-window', async event => {
  if (event.sender !== brokerWindow?.webContents || !acceptedConnection || !mainWindow || mainWindow.isDestroyed()) return;
  if (!tradingPageReady) {
    await new Promise(resolve => mainWindow.webContents.once('dom-ready', resolve));
    tradingPageReady = true;
  }
  const broker = JSON.stringify(acceptedConnection.broker);
  const symbol = JSON.stringify(acceptedConnection.defaultSymbol);
  await mainWindow.webContents.executeJavaScript(`
    document.querySelector('meta[name="backend-broker"]').content = ${broker};
    document.querySelector('meta[name="backend-default-symbol"]').content = ${symbol};
    document.getElementById('google-login').hidden = true;
    document.getElementById('broker-connect').hidden = true;
    const chartApp = document.createElement('script');
    chartApp.type = 'module';
    chartApp.src = '/app.js';
    document.body.append(chartApp);
  `);
  mainWindow.show();
  if (brokerWindow && !brokerWindow.isDestroyed()) brokerWindow.close();
  brokerWindow = null;
  closeSplashWindow();
});

// ── App lifecycle ─────────────────────────────────────────────────────
app.whenReady().then(async () => {
  createSplashWindow();
  createBrokerWindow();
  const exePath = startupExePath;

  if (!exePath || !fs.existsSync(exePath)) {
    closeSplashWindow();
    const searched = app.isPackaged
      ? path.join(process.resourcesPath, 'backend', 'TradingEngine.exe')
      : [
          path.join(path.resolve(__dirname, '..'), 'build', 'TradingEngine.exe'),
        ].join('\n  • ');

    dialog.showErrorBox(
      'VenomCandle — Backend Not Found',
      `TradingEngine.exe was not found.\n\n` +
      `Searched:\n  • ${searched}\n\n` +
      `Build the C++ project first:\n  cmake --build build --config Release`
    );
    app.quit();
    return;
  }

  const startupResult = await startupBackend;
  if (!startupResult || startupResult.error) {
    closeSplashWindow();
    dialog.showErrorBox('VenomCandle — Backend Failed to Start', startupResult?.error?.message || 'Could not start TradingEngine.exe.');
    app.quit();
    return;
  }

  const port = startupResult.port;
  createWindow(port); // preloads the chart module graph behind the broker form
  // macOS: re-create window when dock icon is clicked with no open windows.
  app.on('activate', () => {
    if (BrowserWindow.getAllWindows().length === 0) createBrokerWindow();
  });
});

// Quit + terminate backend when all windows are closed.
app.on('window-all-closed', () => {
  killBackend();
  if (process.platform !== 'darwin') app.quit();
});

app.on('before-quit', killBackend);

function killBackend() {
  if (backendProcess) {
    console.log('[electron] Terminating backend process...');
    backendProcess.kill();
    backendProcess = null;
  }
}
