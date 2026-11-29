# Project notes for coding agents

## Project layout

- `src/` and `include/` contain the C++17 Windows market-data backend.
- `app.js`, `candlestyles.js`, and `frontend.html` are the browser chart client.
- `electron/main.js` launches the backend executable in `build/` during development.
- `include/config.h` contains shared C++ tuning constants and the selected default broker.
- `CMakeLists.txt` compiles the backend and installs the frontend files.

## Build and launch

- `npm start` launches Electron and runs the existing `build/TradingEngine.exe`; it does not compile C++.
- Rebuild the backend with `cmake --build build --config Release` after changing C++ sources or headers.
- In the development Electron flow, the backend serves frontend files from the project root, so frontend edits are picked up on restart without rebuilding C++.
- `npm run pack` and `npm run dist` package the currently built executable and frontend resources.

## Implementation guidance

- Keep broker-specific integration code under `src/broker_adapters/` and `include/broker_adapters/`; shared tick and chart logic belongs in the shared engine.
- Preserve traded volume when aggregating or merging price levels.
- Add shared tuning values to `include/config.h` instead of scattering hardcoded limits.
- Check the working tree before editing. This checkout can contain unrelated in-progress user changes; preserve them and keep changes scoped to the requested work.
