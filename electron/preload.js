// electron/preload.js
// ------------------------------------------------------------------
// Minimal preload for VenomCandle Electron shell.
//
// The renderer (frontend.html + app.js) uses only standard browser
// APIs — WebSocket, fetch, localStorage, IndexedDB. No Node.js APIs
// are needed in the renderer. A small startup bridge is exposed below;
// Node.js APIs themselves remain unavailable to renderer code.
//
// contextIsolation is enabled by default in Electron ≥ 12. This file
// now exposes a small, context-isolated startup bridge for the broker form.
// ------------------------------------------------------------------

'use strict';

const { contextBridge, ipcRenderer } = require('electron');

// Keep the startup bridge limited to broker connection and window handoff.
contextBridge.exposeInMainWorld('venomStartup', {
  getFirebaseAuthState: () => ipcRenderer.invoke('venom:firebase-auth-state'),
  signInWithGoogle: () => ipcRenderer.invoke('venom:google-login'),
  onFirebaseAuthExpired: callback => ipcRenderer.on('venom:firebase-auth-expired', callback),
  connectBroker: credentials => ipcRenderer.invoke('venom:connect-broker', credentials),
  openTradingWindow: () => ipcRenderer.send('venom:open-trading-window'),
});
