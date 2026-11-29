# Offline functional test, November 29, 2026

Tested Bambu Scan 01.00.00.50 on an Apple M5 Max using an isolated copy of a saved four-mode project. The Windows application reported “Device disconnected” throughout. The working copy had private drive mappings, disabled Wine USB drivers and blocked IP traffic.

## Saved scans

Each row represents a separate **Generate mesh → Apply → Save** operation. Counts came from the saved project. All four meshes had texture data.

| Scan mode | Input points | Output vertices | Output triangles | Texture pixels |
|---|---:|---:|---:|---:|
| Blue cross lines | 1,299,594 | 1,327,355 | 2,556,496 | 6,733 × 8,019 |
| Blue parallel lines | 214,210 | 179,969 | 339,771 | 2,367 × 2,683 |
| Near infrared | 1,728,299 | 1,836,655 | 3,600,050 | 7,493 × 9,658 |
| Blue single line | 180,104 | 125,814 | 237,048 | 2,223 × 2,703 |

## Workflow checks

| Operation | Observed result |
|---|---|
| Save, create, reopen | Created a separate project, then reopened the four-mode `.bspr` through File → Open project. Selected all four saved meshes and verified the vertex and face counts in Properties against the table. |
| Export and reopen a compressed project | Exported a `.bsprz` from the home screen and opened it under a new name. The archived tetrahedron reopened with 10 vertices and 16 triangles. |
| Delete and restore a project | Moved the disposable archive copy to Recently deleted. The list went from zero to one entry and back to zero after Restore project. The copy reappeared in My project with the saved 16-face mesh. |
| Rename and sort projects | Renamed the restored copy from the home screen. Its directory and reopened project used the new name. The JSON manifest adopted the new name on the next save with an actual model edit. Sorting by size placed all eight cards in descending order. |
| Export and reimport a subproject | Before the Wine fix, importing a valid `.bssub` left the object list empty. After the fix, the tetrahedron retained all 16 triangles. A separately exported parallel-line scan retained 214,210 points, 179,969 mesh vertices and 339,771 triangles after import and save. |
| Automatic point-cloud merge | Imported a second copy of the same parallel-line scan with the packaged runtime. Feature alignment, merge preview and Apply produced a 217,091-point cloud. The saved project identified both source scans. This exercises the workflow with known overlap. |
| Manual point-cloud merge | Dragged two fresh copies of the parallel scan into the fixed and floating views. Four pairs of manually selected feature points produced a successful preview and a saved 216,211-point cloud. A separate attempt on a scan and an already merged cloud failed registration and displayed a retry message. |
| Point-cloud outlier removal | At sensitivity 80 the app selected 10,893 isolated points in a 214,210-point cloud. One-click delete and Save left exactly 203,317 points. The other copy retained 214,210. |
| Manual point-cloud cleaning | Dragged a rectangle over part of the cleaned scan. The SDK reported 25,076 selected points. Delete and Save left 178,241 points in the project, matching the subtraction. |
| Export textured OBJ | Cross-line OBJ face and vertex counts matched the project. Its MTL referenced the exported 6,733 × 8,019 PNG. |
| Reapply and adjust texture | The texture SDK completed a fresh mapping on the imported parallel-line scan. Moving the brightness slider changed the renderer's recorded lightness from −20 to 73. Restore default parameters returned it to −20. |
| Export and reimport STL and PLY | The parallel-line STL and single-line PLY retained 339,771 and 237,048 faces after reimport and save. |
| Export and import ASC | The infrared ASC had 1,728,299 rows. Separately, the app imported a synthetic 60,000-point sphere and generated a 274,236-face mesh. |
| Refine and simplify | Imported a 40,000-face torus, refined it to 160,000 faces, then simplified it to 127,978. The saved project retained the simplified count. |
| Automatic hole filling | Removed eight triangles from the input torus. The app detected one hole. Its repaired STL had 40,002 faces. Independent edge counting found eight boundary edges before repair and zero after. |
| Manual hole filling | Removed 200 triangles from the top of a cube, selected Plane, and clicked the hole boundary. Independent checks of the exported PLY and STL found 30,200 triangles and zero open boundary edges. The input had 40 open boundary edges. |
| Area and volume | The app computed 24,595.959 mm² and 177,494.812865 mm³ on the original torus. Independent triangle sums gave 24,595.959175 mm² and 177,494.812802 mm³. |
| Distance and angle | On a 100 mm cube, doubling the screen-space separation on one face doubled the measured distance from 6.59 to 13.18 mm. Three perpendicular picks gave 90.00°. On a 30,000-triangle version of the cube, opposite faces measured 100.00 mm apart and adjacent faces gave a 90.00° dihedral angle. The volume and area were 1,000,000 mm³ and 60,000 mm². |
| Selection history | In mesh cleaning, Select all created one undo entry. Undo and Redo both returned success and moved the entry between their respective stacks. |
| Coordinate alignment | Applied **Align to origin → Bounding box center** on a refined tetrahedron. The reference center moved from `(2.8125, 2.8125, 2.8125)` to `(0, 0, 0)` and the app confirmed completion. |
| Full-screen preview | The preview expanded to 3,024 × 1,964. Escape restored the editing controls and the project title. |
| Native Studio handoff | Reproduced the “Bambu Studio is not installed” error with Studio installed on macOS. After the fix, the same menu action exported a four-face OBJ, launched native Studio, and Studio recorded the export directory as its last opened folder. |
| Custom presets | Imported a custom mesh preset ZIP, selected and exported it, then confirmed its name and simplification setting in the exported `.bspreset`. Deleted the preset and verified the manager returned to its empty state. Supplying an unpackaged preset produced an import error. |

## Port and diagnostic checks

| Component | Observed result |
|---|---|
| Installer | Verified the official installer hash. Swift and Python extraction produced identical contents across 371 files, including the offline firmware files. |
| Launcher | Tested first-run prefix setup, restricted drives, engine startup, WLAN service, Wine command execution and shutdown. Regression tests cover an incomplete installer command, a failed socket handshake, preserving an existing Windows Studio executable, and reset with a stale PID. |
| Compute | Six Rust tests passed. Prepared all 46 vendor CUDA modules. The Wine CUDA harness passed 12 checks, including CUDA–OpenGL interop, in normal and precompiled operation. |
| Super-resolution | Native fallback and Metal tests passed. The Windows-in-Wine test exercised all 12 exports. |
| Display runtime | Compared four 256 × 256 geometry-shader renders on GPU and software OpenGL. All four matched within eight RGB levels at every pixel. Separate depth and stencil attachments returned an incomplete framebuffer. Packed depth/stencil formats worked. Also exercised OpenMP work distribution, DXGI enumeration and Vulkan formats. |
| Wine directory handling | The standalone regression tries to rename a directory while it is being enumerated. Stock WineHQ 11.0 x64 failed with sharing violation 32. The patched runtime passed. The build applies this change only to the identified Wine binary. Custom runtimes require a separate check. |
| WLAN | Native and Wine dry-run harnesses covered interface enumeration, profiles, a nonexistent network and a simulated disconnect. |
| Distribution | The packaged arm64 app and mounted DMG passed the repository's signing and clean-bundle checks. The final packaged Wine passed the directory rename regression and reopened both imported meshes with their expected counts. DMG SHA-256 `dc6440ab6d7651501c97f4159ad68263dab0f5f0fe9c68f3cdcd2fdf60a0c403`. |

## Verification limits

On the 12-triangle cube, the vendor SDK rejected the plane preview for point-to-plane and dihedral measurements. Both operations passed on the denser cube. General and 3D preferences opened. Camera commands were exercised for the measurement tests. Material appearance, manual alignment quality and other visual results require an observable viewport. macOS screen recording and Accessibility access were unavailable to the test process.

Six additional Advanced editing controls reported that a connected device was required. Manual marker registration and alignment accuracy between independent scans also remain unverified.

Scanner acquisition, calibration, physical USB/Wi-Fi transport, firmware updates and account-dependent operations were outside this run. The vendor log also reported a missing `objectSize` column when loading a scan-mode setting. Its effect on a live scan preset is unknown.
