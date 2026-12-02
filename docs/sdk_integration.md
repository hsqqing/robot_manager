# EFORT SDK V2.8 integration notes

## Validated source material

The adapter is based on the bundled `C++SDK使用手册_V2.8.pdf`,
`EfortSdk.h`, `SdkConstDef.h`, and `SdkStructDef.h`.
The ER7-900 product sheet, mechanical, electrical, operation and safety
manuals are under `3rdparty/efort_sdk/docs/ER7-900/`.

The manual is V2.8.0 dated 2026-01-16 and states that the Linux SDK was built
with GCC 5.4.0 and may be consumed by GCC 5.4 or newer. `SdkConstDef.h` reports
SDK version 280, while `EfortSdk.h` and `SdkStructDef.h` still identify
themselves as V2.7.4. This source package mismatch must be confirmed with EFORT
before a production release is frozen.

The service itself uses `std::optional`, `std::variant`, and other C++17
library facilities, so its supported build floor is GCC 9 or Clang 10 rather
than the SDK producer's GCC 5.4 compiler.

## Linux ABI

The primary runtime files have been inspected as ELF binaries:

| File | Architecture | Used by deployment |
| --- | --- | --- |
| `libEftSdk.so` | x86-64 | yes |
| `liblog4cpp.so` | x86-64 | yes |
| `librlibcpp.bcc.so.1` | x86-64 | yes |
| `librlibcpp.tool.so.1` | x86-64 | yes |
| `liblog4cpp.so.2.9*` | AArch64 | no |

`libEftSdk.so` directly requests the unversioned `liblog4cpp.so`, so the
production installer deliberately excludes the AArch64 versioned files.
After every SDK update, re-check the ELF architecture of each runtime file
and the dependency set of `libEftSdk.so` before shipping.

The four selected libraries are installed together under
`/usr/local/lib/robot-manager` by the default deployment. The executable has a
relative install RPATH, and the supplied systemd unit also sets
`LD_LIBRARY_PATH` to that private directory so transitive SDK dependencies are
resolved consistently. Adjust both paths when using a non-default install
prefix.

The SDK exports C++ standard-library types such as `std::string` and
`std::vector`; therefore compiler ABI compatibility matters. The supplied
library contains the GCC 5+ `std::__cxx11` ABI symbols. Do not set
`_GLIBCXX_USE_CXX11_ABI=0` for this build.

## Supported robot models

All three deployed models use the same driver and six primary ER axes:

| Model | Axes | Rated payload | Nominal reach | Runtime validation |
| --- | ---: | ---: | ---: | --- |
| ER150-2700 | 6 | 150 kg | 2700 mm | `GetCurrentRobotType` |
| ER7-900 | 6 | 7 kg | 911 mm | `GetCurrentRobotType` |
| ER155-3200 | 6 | 155 kg | 3200 mm | `GetCurrentRobotType` |

The ER7-900 mechanical manual V1.8.4, §2.6, Table 2-2 (pp. 11–12), gives
the maximum joint travel in degrees. In J1–J6 order the ranges are
`[-170,170]`, `[-135,100]`, `[-75,200]`, `[-190,190]`, `[-120,120]`, and
`[-360,360]`. The configuration loader checks site limits against these
outer bounds. The shipped profile leaves motion disabled until the six site
limits have been verified and `limits.motion_enabled: true` is explicitly set.
The EC2-C electrical manual V1.2.4, Table 4.4.7 (p. 52), lists ETH3B (LAN) for
external communication. It shares ETH3A's factory address, `192.168.1.12`.
Use the actual cabinet address on installations with a different network setup.
MoveL and MoveC also require a verified, site-specific XYZ workspace; SDK
reachability validation is not treated as a cell-safety envelope.
The workspace is tied to one configured controller work-object frame, and
Cartesian requests using another frame are rejected rather than compared in
the wrong coordinate system.
Controller-program execution additionally requires
`limits.program_execution_enabled: true` and a nonempty
`limits.approved_programs` allowlist. The service may start only an approved
program that it successfully loaded during its current process lifetime. These
controls are independent because an already-loaded controller program cannot
be validated point by point by the service.

## Implemented API mapping

| Service capability | EFORT SDK call |
| --- | --- |
| Connect/disconnect | `ConnectRobot`, `DisconnectRobot`, `IsConnected` |
| Validate model | `GetCurrentRobotType` |
| API control | Local acquisition through `EnableApiControl`, confirmed by `IsApiControl` |
| Servo power | Automatic `PowerOn` and `PowerOff`, manual `PowerOffManual` |
| Global speed | `SetGlobalSpeed` |
| Clear ordinary alarm | `ClearAlarm` after `GetCurrentEmgStatus` |
| Joint motion | `CheckTarget(PointJ)`, select requested frames, then nonblocking `MJOINT` |
| Linear motion | `CheckTarget(PointC)`, select requested frames, then nonblocking `MLIN` |
| Circular motion | Check via and end as `PointC`, select requested frames, then `MCIRC` |
| Hold/resume | `MOVEHOLD` for SDK point motion, `MOVERESUME` for motion held by the service |
| Controlled stop | Stop the tracked jog or running program as applicable, hold moving SDK points and clear pending points |
| Jog | `SetJogMode`, `Jog1..6Plus/Minus` |
| Program | Wait for `LoadProgram`, start the approved file by name with `LoadWithStartPro`, stop with `StopProgram` |
| State | `GetRobotStatusData`, emergency/servo/alarm queries, `GetMoveState2`, `GetJointPos`, `GetBaseCoordinatePos2` |
| Alarm details | `GetAlarmData(ALA_CURRENT)` |
| Digital I/O | `ReadDIn`, `ReadDOut`, `WriteDOut` |

EFORT V2.8 does not expose a distinct quick-stop API in the supplied header.
The adapter rejects `QUICK_STOP` instead of pretending that `MOVEHOLD` has a
certified quick-stop meaning. Hardware emergency stop and STO remain outside
this service.

## Units and motion completion

- `MJOINT` receives six joint values in degrees and speed in the range 1-100%.
- `RobotPos` and `PointC` use millimetres and Euler angles in degrees.
- The zoned `MLIN` overload (§2.3.85) takes six pose values. Nonblocking
  MoveL requires zero for all four configuration and turn fields. The adapter
  rejects other values before sending motion. `MCIRC` (§2.3.92) carries all
  four fields in each point and specifies its TCP speed in mm/s.
- Negative zones select blocking SDK behavior. The service accepts only
  nonnegative blend values and uses nonblocking calls so Stop can be processed.
- State polling uses `GetMoveState2` for SDK, RPL and manual motion. For an
  accepted single-point move the driver also samples `GetMoveState`
  (§2.3.112–113, pp. 74–75) and waits for observed movement followed by idle.
  An idle MoveJ can also finish if all six measured angles equal the target.
  A short Cartesian move completed between samples can reach its deadline
  without an observable completion. The same applies to an RPL program whose
  terminal state cannot be distinguished from the previous run. Check the
  controller state before deciding whether to submit further motion.
- EFORT digital input/output indices are 0–175. The standard EC2-C provides
  16 user inputs and 16 user outputs, with optional expansion (§4.4.4).
  Configure the write allowlist from the cabinet wiring and controller I/O map.

## Known validation still requiring hardware

Complete the following checks on the target Linux station and controller:

1. Link and load all four x86-64 runtime libraries on the production Linux
   image.
2. Confirm controller firmware compatibility with SDK constants V2.8 and the
   V2.7.4-labelled headers.
3. Record the exact strings returned by `GetCurrentRobotType` for all three
   robots and extend aliases only if required.
4. Measure `ConnectRobot`, `GetRobotStatusData`, `GetMoveState2`, and Stop worst
   case latency.
5. Verify `MOVECLEAR` behavior after hold and after already-completed motion.
6. Validate tool/work-object selection and Euler-angle conventions on each
   controller.
7. Fill site joint limits, speed limits, writable I/O, and perform low-speed
   acceptance in a cleared work cell.
