# ViroRenderer on WebAssembly

## Building the shipped renderer

`build_web.sh` is the one that matters: it produces `viro-web.js`, `.wasm` and
`.data`, the renderer that `@reactvision/viro-web-renderer` publishes, and through
that package everything Viro renders on the web.

```sh
source ~/emsdk/emsdk_env.sh
./build_web.sh
# → products/build/viro-web.{js,wasm,data}
```

Then, from the package beside this checkout:

```sh
cd ../../viro-web-renderer && npm run copy-wasm && npm test
```

Its test suite is what catches the two ways this goes wrong: a binary older than
the TypeScript declared over it, and a preloaded font the package may not
redistribute.

Build from a clean tree. The script stamps the commit into the binary and
appends `-dirty` when the working copy has changes, which is the difference
between an artifact someone else can reproduce and one only your machine ever
had.

### What gets baked in

`preload/` is embedded into `viro-web.data` with emscripten's `--preload-file`,
so **everything in that directory is redistributed with the package**. It holds
the GLSL the renderer loads at runtime and one font, `Roboto.ttf` — Apache 2.0,
with its licence beside it, and the same face Viro renders text in on Android
and Quest. A font that cannot be redistributed cannot go in there; that mistake
held the package at unpublished for weeks. The `Roboto-*.ttf` faces in `fonts/`
are redistributed too, copied into the package by `npm run copy-wasm`, so the
same licence rule applies to them.

## Command line builds

1. Download Emscripten
2. Run Emscripten's environment script to set the environment (change path below to your Emscripten SDK)
```
source ~/Source/emsdk/emsdk_env.sh
```
3. Build the `viro_fbx_test` target
```
emcmake cmake -H. -Bproducts -DCMAKE_BUILD_TYPE=Debug
cmake --build products --target viro_fbx_test -- -j 4
```
4. Start a local webserver to run the target using the run script
```
./run.sh
```
5. Navigate to http://localhost:8080/viro_fbx_test.html

## CLion builds

1. Download Emscripten
2. Download CLion
3. Open CLion and choose 'Create project from existing sources'
4. Choose the `virocore/wasm` folder
5. Wait for it to sync for a bit
6. If the IDE tells you that project sources are located outside the project would, and asks you if you would like to chnage the project root, hit 'YES' (Change the project root). This *should* happen.
7. Open up preferences (Command-Period)
8. Navigate to `Build, Execution, Deployment` -> `CMake`
9. Create a new Profile called 'Emscripten'
    * Name: Emscripten
    * Build type: Release
    
    * For the following options, use _your_ paths; `<emsdk>` below is your Emscripten SDK directory
    
     _Example_ 
    * CMake options: `-DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=<emsdk>/upstream/emscripten/cmake/Modules/Platform/Emscripten.cmake`
    * Environment Variables
        * EMSDK: `<emsdk>`
    * Generation path: products

10. DELETE the other profiles (e.g. Debug): this forces CLion to also use the Emscripten profile when compiling in the IDE
11. Wait for the IDE to sync
12. At the top right, change to Emscripten, and the target you want to build (e.g. viro_fbx_test)
13. Build!
     Note: if you can an error that the working directory `Products` does not exist, create it under virocore/wasm

14. To run with CLion, go to  `Run` -> `Edit Configurations` 
15. Choose the desired target: e.g. `viro_fbx_test`
16. Set Executable to `run.sh` (in the virocore/wasm directory)
17. Set Environment Variable: `PATH=$PATH:<emsdk>/upstream/emscripten:/usr/bin`
      (Note: change to _your_ Emscripten path. The usr/bin is for Python)
18. Run!
19. Navigate to http://localhost:8080/viro_fbx_test.html



