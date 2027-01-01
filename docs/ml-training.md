# Training the models in the simulation

Everything here runs in software; no drone or other hardware is involved. `scripts/train.ps1` starts its own
headless Unreal simulation and stops it afterwards, so the editor does not need to be open. Run it from the
repository root in PowerShell.

| Model (module) | Commands | Needs |
|---|---|---|
| Flight policy, PPO (C1) | `fly`, then `test` | `rl` packages |
| Patrol agent, PPO: finds and reports disasters | `patrol`, then `patrol-test` | a trained flight policy for the test |
| Risk forecast, LSTM and XGBoost (D4) | `data`, then `risk` | `ml` packages |
| Hazard detector, YOLO (D1) | `data -Images`, then `detect` | `ml` packages |

```powershell
.\scripts\train.ps1 fly
```

This trains for 1,000,000 steps and then compares the policy with random actions on 50 unseen scenarios.
About once a minute it prints the success and crash rate of the last 100 flights and the time left.

- **Stop** with Ctrl+C. Progress is saved.
- **Continue** a stopped run with `.\scripts\train.ps1 fly -Resume`. To train a finished run for longer, also give
  a larger total, such as `-Steps 2000000`.
- **Start another** with `-Name second`. An existing run is never overwritten.
- **Check** the best policy on 50 other scenarios with `.\scripts\train.ps1 test`.

Results are in `runs/flight/`: `main.pt` (final policy), `main-best.pt` (highest success over 100 training
flights), `main-checkpoints/`, `main.monitor.csv` (one row per flight) and `main.metrics.json` (the evaluation).

The `data` command flies a scripted pilot over the hazards of 20 seeded scenarios. Run it again to finish
an interrupted dataset, or with `-FirstSeed 21` to add 20 more (`-FirstSeed 201` with `-Images`, which
chooses its 20 from 200 worlds). It stops before the drive has less than 3 GB free.

`detect` can be continued after Ctrl+C or a shutdown with `-Resume`; it goes on from the last finished epoch. A
finished detector is never overwritten. To train another on the same recordings, use `-Name second -DataName main`.

If Unreal Engine 5.8 is not found, add `-Engine "D:\UE_5.8"`. After changing C++ code, rebuild the project
before training. Close the Unreal Editor if memory is short: each simulation needs about 2 GB without images.

## Several drones

The simulation can put a docking station in each of the five named regions (Village, Forest, RiverFloodplain, Hilly,
Industrial), each with its own drone. The Village has the original station and drone, `DRN-001`; the others are
`DRN-001-2` to `DRN-001-5`. A station stands on the most level open ground near the middle of its region, clear of
trees, buildings, roads and streams. A drone stays within 800 m of its station along each axis, so it leaves hazards
beyond that to the others.

- **Press Play** in the level and all five drones take off and patrol their regions by themselves. The four extra drones
  record sensor values but no pictures, to keep the frame rate up. Set `Stations In Other Regions` on the level's
  docking station to 0-4 to have fewer.
- **Record with several** by adding `-Drones 2` to `-Drones 5` to `data`. They fly in the same world at the same time,
  each with a pilot of its own. If the first one crashes or its battery runs out, the scenario ends; another drone just
  stops, and the rest fly on.
- **When a trainer or the dashboard takes control**, the extra stations are removed, except those that `-Drones` asked for.

Each drone's records are filed under its own ID. For the risk models each drone is a separate series of readings. All
the drones of one scenario are held out together, so more drones give more readings but not more independent scenarios.
Without pictures, five drones recorded about 1.9 times as many readings per minute as one on a laptop.

In Python, `UnrealAgentBridge.reset(drones=3)` starts them, `observation.fleet` holds the state of the other two, and
`step(..., fleet=[...])` takes one command for each of them.

## The living world

A living world starts from a seed: the same seed always gives the same weather and the same disasters. Weather
develops by itself (sun, cloud, rain, storms with lightning, fog, snow), wind and time of day change, and the
ground remembers it: soil soaks, streams rise, vegetation dries out and snow builds up. Disasters follow from that
state. Long rain leads to floods and landslides, dry fuel or lightning to forest fires, strong wind to storm damage,
deep snow to avalanches. Earthquakes come unannounced and can damage buildings or start a landslide.

`data`, `patrol` and `patrol-test` use living worlds. Flight training keeps its simpler fixed scenarios.

To look at the disasters, open the level in the editor, press Play and use the console:

- `aero.Look flood` shows one; the others are `fire`, `landslide`, `quake`, `damage`, `storm` and `avalanche`. A
  number after the name starts it that many seconds in.
- `aero.Tour` shows them all in turn and saves a picture of each.

## The patrol agent

```powershell
.\scripts\train.ps1 patrol
.\scripts\train.ps1 patrol-test
```

The agent patrols for 15 minutes without being told what will happen or where. Every ten seconds it chooses where to
fly next and whether to report a disaster, with its type and place. It sees its own sensors, camera sightings and a
map of what it has seen so far. It gains for correct reports, more for early ones, and loses for false
reports, for disasters that nobody reported and for crashes. The trained flight policy does the flying.

Training takes place in a fast copy of 4,000 planned worlds, because millions of decisions would take weeks in Unreal.
There the camera detector is imitated, with misses, wrong types and lookalikes. `patrol-test` then flies the agent in
the real simulation, through 50 worlds it has not seen, against a fixed search pattern with a fixed reporting rule.
Its camera sightings are still imitated there, so the result does not show how well it works with the real detector.

Results are in `runs/patrol/`: `main.pt`, `main.metrics.json` (training) and `main.exam.json` (test).

## Set up

Install the packages from the repository root (Python 3.11+). Leave out `,ml` if you only train the flight policy:

```powershell
$venv = Join-Path (Resolve-Path '.').Path '.venv'
$env:PIP_CACHE_DIR = Join-Path $venv 'pip-cache'
$env:TEMP = Join-Path $venv 'tmp'
$env:TMP = $env:TEMP
New-Item -ItemType Directory -Force $env:PIP_CACHE_DIR, $env:TEMP | Out-Null
& (Join-Path $venv 'Scripts\python.exe') -m pip install `
  --cache-dir $env:PIP_CACHE_DIR `
  -e .\packages\schemas -e ".\python[rl,ml]"
```

The virtual environment, pip download cache, and temporary install files are all placed beneath
the repository's `.venv` directory. When the repository is on D:, these files stay on D: as well.

## Measured results and limits

Flight policy, 300,000 steps with the default settings on a laptop CPU (just under 10 minutes): 18 of 20 unseen
scenarios reached the goal with no crash. Random actions reached none and crashed 17 times. This is one run with
one training seed, in simulation.

Patrol agent, 5,000,000 decisions (about 20 minutes on a laptop CPU), against a fixed search pattern whose reporting
threshold was tuned for it:

| Unseen worlds | Pilot | Disasters found | Reports that were right | False reports per patrol | Crashes |
|---|---|---|---|---|---|
| 40, flown in Unreal | Agent | 33 % | 83 % | 0.17 | 0 |
| 40, flown in Unreal | Fixed pattern | 25 % | 83 % | 0.12 | 0 |
| 1,000, fast copy | Agent | 38 % | 79 % | 0.21 | not modelled |
| 1,000, fast copy | Fixed pattern | 28 % | 72 % | 0.23 | not modelled |

The lead is clear over 1,000 worlds; 40 are too few to prove it in Unreal. The agent still misses about two thirds of the
disasters: one drone sees little of the area in 15 minutes. It is one run with one training seed, and the camera
sightings were imitated.

Risk LSTM, 79 scenarios recorded in the living world. The 40 newest were chosen for their floods, landslides and
structural damage. Precision and recall are at a cut-off of 0.5. The ranking score (area under the ROC curve; 0.5 is
guessing, 1.0 perfect) says how well it orders dangerous above safe moments. The averages come from five different
choices of held-out scenarios; "before" was trained without the 40 new scenarios and tested on the same held-out ones:

| Hazard | Saved model: precision / recall | Average precision / recall | Ranking score before | Ranking score now |
|---|---|---|---|---|
| Flood | 0.22 / 0.92 | 0.20 / 0.93 | 0.82 | 0.84 |
| Fire | 0 / 0 | 0.11 / 0.77 | 0.79 | 0.81 |
| Landslide | 0.18 / 0.83 | 0.20 / 0.77 | 0.66 | 0.66 |
| Structural damage | 0.10 / 0.82 | 0.07 / 0.41 | 0.46 | 0.54 |

The new recordings helped little. The model orders flood and fire danger well but warns far too often, so do not read its
output as a probability: its Brier scores are worse than always answering the average rate. Landslides are weak, and
structural damage is close to guessing: it follows earthquakes, which come unannounced. Fire is rare (13 of the 79
scenarios), so its figures depend on which scenarios are held out; the saved model missed every fire in its own. The best
epoch was picked on the held-out scenarios, so these figures are slightly flattering.

XGBoost on the saved model's split: precision/recall 0.39/0.44 for flood, 0/0 for fire, 0.11/0.12 for landslide and
0.27/0.27 for structural damage. It gives fewer false warnings and misses more.

YOLO detector, 30 scenarios recorded in the living world (1,233 training frames from 24 of them, 720 held-out frames from
the other 6, 30 epochs, 2 hours 25 minutes on a laptop CPU): mAP50 0.20 overall.

| Class | mAP50 | Held-out boxes (scenarios) |
|---|---|---|
| Forest fire | 0.49 | 26 (1) |
| Landslide | 0.49 | 69 (5) |
| Earthquake | 0.29 | 52 (4) |
| Storm damage | 0.05 | 43 (3) |
| Structural damage | 0.03 | 31 (2) |
| Flood | 0.01 | 18 (4) |
| Avalanche | 0.00 | 12 (1) |

At 25 % confidence it named the right type in 67 of the 199 held-out pictures that show a hazard, and raised an alarm on
32 of the 521 that show none. On the same pictures the detector trained before the living world reached mAP50 0.01
over its five classes, against 0.26 for this one. Fire and avalanche are judged on one scenario each, and the best
epoch was picked on these pictures. The app has no earthquake, storm damage or avalanche hazard, so it ignores
those classes. Training starts from the local synthetic model and sends no usage statistics.

- **Risk data.** The drone visits the sites of coming disasters and some quiet places, one at a time. Earthquakes,
  storm damage and avalanches are left out, because the risk model does not forecast them. Readings taken outside the
  map's named zones are used too; the LSTM's metrics file counts them as `records_outside_zones`.
- **Detector data.** The camera pilot flies to active disasters, the least photographed first, and sometimes to a quiet
  place. A box surrounds the parts of a hazard the camera can see, found by comparing its meshes with the scene depth.
  Hazards that are hidden, or less than 15 % visible within the picture, stay in the JSON record, marked `occluded`, but
  are not labels. Labels are version `aero.labels/4`; the dataset builder refuses to mix them with older recordings.
- **Empty pictures.** About two thirds of the recorded pictures show no labelled hazard. `detect` keeps enough of them to
  make up a quarter of the training pictures (`--train-empty-share 0.25`); the held-out pictures are left as recorded.
- **Held-out scenarios** are whole scenarios, chosen so that every hazard is shared as evenly as possible between
  training and testing.
- **Hazards are animated but not photographic**: flowing muddy water, a fire front with smoke and burnt ground,
  sliding rock, cracks, collapsing walls, fallen trees and powder snow. A detector trained on them will not recognise
  real disasters reliably. There is no smoke class.

# The risk model in detail

The risk-training pipeline consumes the scalar sensor records and disaster timeline written by
`unreal/AeroSentineal 5.8 - 5`. By default it trains one multi-label LSTM to forecast floods, fires,
landslides, and structural damage at a sampled location.

## Generate a dataset by hand

`scripts/train.ps1 data` does all of this. To record a dataset from the editor instead:

1. Open `unreal/AeroSentineal 5.8 - 5/AeroSentineal.uproject` in Unreal Engine and run `L_Gangtok`.
2. Keep the simulation running long enough to cover the input window and forecast horizon. Scalar
   sensor components write measured values by default; their ground-truth fields are used only as
   labels.
3. Generate multiple scenario seeds for a meaningful held-out evaluation. Call
   `UAeroDisasterSubsystem::ResetScenario(seed)` between episodes, or start separate play sessions.
   Each play session and seed is recorded in the dataset, so later runs do not overwrite earlier
   samples.

Records are written beneath `Simulation/Datasets/<Sensor>/<DroneId>/<RunId>/`, with the scenario
timeline beneath `Simulation/Datasets/GroundTruth/<DroneId>/<RunId>/`. Set `DatasetRootDirectory`
under **Project Settings -> Game -> AeroSentinel Simulation** to change the output root. A run must
contain continuous samples and at least one triggered event; windows without a complete future
label horizon are excluded.

For image-detection training, validate the Unreal export and build a run-disjoint YOLO dataset:

```powershell
python "unreal/AeroSentineal 5.8 - 5/Simulation/Tools/validate_dataset.py" `
  "unreal/AeroSentineal 5.8 - 5/Simulation/Datasets"

python scripts/build_unreal_yolo_dataset.py `
  "unreal/AeroSentineal 5.8 - 5/Simulation/Datasets" `
  runs/unreal-yolo --sensor RGB --val-fraction 0.2

python -m aerosentinel.perception.train_yolo --data runs/unreal-yolo/dataset.yaml
```

The builder copies frames with their adjacent labels, retains empty labels as verified negatives,
and assigns whole scenario runs to one split. Use multiple seeds and inspect sampled frames and boxes
before training; this does not establish real-world detection performance.

For live local monitoring, start `make api` and `make ingest-unreal` in separate terminals before
running the Unreal level. The watcher forwards the exported observations to the API, which persists
them, runs the scalar detection and baseline-risk pipeline, and broadcasts any resulting alerts.
The launcher writes live records under `Saved/DarjeelingLab`; `make ingest-unreal` uses that directory
and `darjeeling-live` by default. This live feed is separate from `Simulation/Datasets`, which is
used by the training workflows below.
This telemetry path is one-way. To control the Unreal simulation, use
`aerosentinel.autonomy.unreal_bridge.UnrealAgentBridge` with the project
`Simulation/AgentBridge/` directory. It exchanges sequenced session/step actions and observations;
Unreal clamps the command envelope and returns control to its mission after two seconds without a
renewed command. Run a small test while the level is playing with
`python scripts/control_unreal_sim.py --vx 100 --steps 10`; command velocities are in cm/s in the
drone's heading frame. It is not a ROS 2/PX4 or real-flight bridge.

## Train a PPO policy in Unreal

The original action bridge was not a valid RL transition loop: it returned before the drone moved,
used the drone's current location as its own waypoint, exposed ground-truth hazard values in the
policy vector, and left externally controlled drones in the charging state. Those issues are
corrected in the bridge and pawn: each action now advances a fixed simulation interval before reward
and next observation are published; resets choose a real patrol goal and accept an explicit
scenario seed; the policy observation contains relative goal position and sensor/
proprioceptive values, not hazard labels or hazard locations; the battery drains during control;
and success/failure rewards are one-shot.

### Flight physics

The drone is a simulated 2.4 kg quadrotor (`Drone/AeroFlightModel.h`), integrated at 400 Hz inside
each simulation slice. A policy commands velocities; an onboard autopilot has to achieve them.

| Modelled | Not modelled |
|---|---|
| Mass, inertia, tilt, motor lag and thrust limits | Blade flapping, vortex ring state, icing |
| Body and rotor drag, air density, ground effect | Wind shaped by terrain or buildings |
| Mean wind growing with height, plus Dryden turbulence | Sensor and state-estimate noise on pose and wind |
| Battery load from thrust and airspeed, voltage sag | Temperature and ageing effects on the battery |
| Contact with world geometry; above 2 m/s is a crash | Partial damage, collisions of individual rotors |

Mass, inertia, drag area, rotor positions and the collision box come from the drone model itself.
`Blender/scripts/build_survey_drone.py` builds the mesh and writes `Drone/AeroAirframeData.h` from it;
`Content/Python/import_survey_drone.py` imports the result into Unreal. Edit the script, rerun both and
rebuild, so that the drone on screen and the one in the physics stay the same. Part densities, motor
and propeller coefficients are plausible values, not measurements, so identify them from flight logs
before expecting a policy to transfer. Retrain policies whenever the airframe changes.

Each seeded reset fixes the hazards, goal, airframe and wind, and replays identically for the same
actions. Goals lie 100-400 m from the dock across the hillside, 40-140 m above the ground beneath them,
so a goal can be hundreds of metres below the dock or above it. Mass varies by 8%, thrust by 5%, drag and motor lag by
20%, and the 10 m wind is drawn from 0-8 m/s. Turn this off with `bRandomizeEpisodeDynamics` on the
pawn. Dashboard missions always fly the nominal airframe and refuse wind above 12 m/s.

`python/tests/test_flight_model.py` compiles the model without Unreal and checks it against
closed-form physics. It is skipped when no C++ compiler is available.

Policies trained on the removed L_AeroValley level saw flat ground and goals above the dock only. They
load, but retrain them for L_Gangtok ([the world and its sources](world-builder.md)).

Policies trained before this model used 14 observation values and instantaneous motion. They are
rejected on evaluation and must be retrained.

This is not a camera-perception policy, ROS 2/PX4 controller, or flight-ready artifact. On Unreal
Engine 5.8.4 the build, a full dashboard mission and a 1,024-step PPO smoke run have completed with
this physics. No policy has yet been trained to competence on it.

Run the bridge, environment, trainer and seed-audit tests without launching Unreal:

```powershell
.\.venv\Scripts\python.exe -m pytest `
  python\tests\test_unreal_rl_env.py `
  python\tests\test_unreal_agent_bridge.py `
  python\tests\test_unreal_rl_training.py -q
```

Unreal sends 21 values: position, velocity, yaw, altitude, battery, goal, measured temperature and PM2.5,
roll, pitch, yaw rate, horizontal wind, and downward and forward range. There are no camera pixels.
`UnrealDroneEnv` turns the horizontal vectors into the drone's heading frame, the frame its actions use, and
adds the direction and logarithmic distance to the goal: 25 values in all. Policies trained on other inputs
are refused. An action lasts 0.1 simulated seconds and an episode at most 60.

### How the trainer talks to Unreal

`train_unreal_rl train --launch`, which `scripts/train.ps1` uses, starts Unreal with `-AeroBridgePort`. That
opens a socket on 127.0.0.1, so only programs on this computer can reach it. Without rendering, Unreal answers
several steps per frame: about 0.8 ms per step, against 64 ms for the files under `Simulation/AgentBridge`. Both links
carry the same messages and fly identical trajectories. The dashboard and its missions still use the files.
`-AeroNoRecords` keeps training from writing thousands of sensor and report files an hour.

To use a simulation you started yourself, leave out `--launch` and give `--bridge-directory`, and
`--bridge-port` if it has one. Run only one trainer per simulation.

The trainer implements PPO in PyTorch with a tanh-squashed Gaussian actor, value critic, generalized advantage
estimation and the clipped objective. If Unreal stalls, for example because the computer slept, the trainer
drops that episode and goes on. It rejects evaluation seeds that overlap training episodes. Tune settings
only against validation scenarios, then reserve a new seed range for the final test. Install `tensorboard`
before using `--tensorboard-log`. See all options with `train_unreal_rl train --help`.

The trainer defaults to PyTorch's standard linear-layer initialization because orthogonal
initialization triggered a native access violation with the installed Windows CPU PyTorch build.
Pass `--orthogonal-init` only when that initialization has been verified on the training machine.

```powershell
.\.venv\Scripts\python.exe -m aerosentinel.autonomy.train_unreal_rl evaluate `
  runs/flight/main-best.pt --launch `
  --episodes 50 `
  --seed 500000 `
  --device cpu
```

Use distinct scenario seeds for evaluation and never select a model solely from training return.
The trainer reports all outputs as `simulation_only: true` and `deployable: false`; Unreal PIE
execution and held-out-seed results are still required and are not claimed by this repository change.

## Train

Train from the Unreal dataset:

```powershell
python -m aerosentinel.intelligence.train_risk `
  --data "unreal/AeroSentineal 5.8 - 5/Simulation/Datasets" `
  --output models/aerosentinel-risk.pt `
  --window-steps 12 `
  --horizon-seconds 300
```

Add `--model xgboost` to train gradient-boosted trees instead, one classifier per hazard, on the same inputs,
labels and held-out scenarios. They see each reading's last value, mean, range and change over the window.
Compare the two `.metrics.json` reports before choosing one; `risk_xgboost.load_xgboost_predictor` loads the result.

Hazards in newly recorded scenarios follow from simulated weather and ground state, by simple rules rather than
measured statistics, so a model can learn causes within one scenario. For slow build-up over weeks, use the
synthetic history further down.

The loader combines sensor records at each simulation instant and uses measured rainfall,
soil-moisture, water-depth, weather, gas, thermal, and location features. It uses future local
ground truth and the spatially resolved disaster timeline to label whether a hazard starts within
the requested horizon. Ground-truth sensor values are never model inputs. Sensor dropouts are
forward-filled only up to the configured staleness limit, with availability indicators supplied to
the model.

The command saves a PyTorch checkpoint and a sibling `.metrics.json` report. The checkpoint
contains the model weights, feature normalization, input/target names, forecast horizon, training
configuration, and validation metrics. Use `aerosentinel.intelligence.risk_lstm.load_predictor`
to load it and call `predict_proba` with the latest raw feature window.
CPU training and prediction default to one PyTorch intra-op thread because this Windows/PyTorch
environment raised native access violations in the LSTM with higher thread counts. Increase
`--torch-threads` only after verifying the selected PyTorch build; the chosen count is recorded in
the checkpoint metadata.

Every selected hazard must have positive examples in the training split; otherwise training stops
instead of saving a model that can only learn to predict "no event" for that class. To train a
single-hazard prototype while collecting the other scenarios, pass for example `--hazards fire`.
Predictions from that checkpoint contain only the selected hazard(s).

Evaluation is split by `(run id, scenario seed)` when multiple scenarios are present. For one
scenario, the pipeline uses a chronological split and purges overlapping forecast windows. If the
run is too short to create that split, training stops with a specific data-coverage error instead
of reporting a misleading score.

This model is an offline simulation-trained prototype. Validate calibration and performance on
held-out scenarios and real sensor data before using its scores to drive operational alerts.

## Synthetic-only model smoke tests

### Generate six months of observations

Run these PowerShell commands from the repository root. The exporter works offline. The second
command uses the optional Python `ml` dependencies described above.

```powershell
.\.venv\Scripts\python.exe .\scripts\generate_synthetic_history.py `
  --output .\runs\b2-six-month --days 180 --seeds 12 --zones-per-seed 5 --seed 42

.\.venv\Scripts\python.exe .\scripts\train_synthetic_risk.py `
  --data .\runs\b2-six-month --output .\runs\b2-six-month-risk.pt --device cpu
```

Use a new output directory for each export. `manifest.json` records the date range, production
schema version, scenario seeds, and label counts. Each scenario has a production `Observation`
in every line of `observations.jsonl`, with matching daily flood and fire labels in
`ground_truth.jsonl`. Matching records share a region, zone, and timestamp.

Entire scenarios belong to `train`, `validation`, or `test`. The trainer uses validation to
select a checkpoint, then reports test metrics for that checkpoint in the `.metrics.json` file.
By default, each window uses 14 days of observations to predict the start of a hazard during the
next three days. Run the exporter with `--help` for date range and scenario options.

### Run the built-in generators

The Unreal bounding boxes are simulation proxies and do not establish detector performance on
representative imagery. For repeatable pipeline checks, generate separate synthetic datasets and
train non-deployable baselines:

```powershell
python scripts/train_synthetic_risk.py `
  --output models/aerosentinel-risk-synthetic.pt `
  --seeds 16 `
  --zones-per-seed 6 `
  --days 365 `
  --window-steps 14 `
  --horizon-days 3 `
  --epochs 30 `
  --batch-size 128 `
  --seed 42 `
  --device cpu

python scripts/train_synthetic_yolo.py `
  --output models/aerosentinel-yolo-synthetic.pt `
  --train-per-class 120 `
  --validation-per-class 40 `
  --image-size 256 `
  --epochs 20 `
  --batch-size 16 `
  --seed 42 `
  --device cpu
```

The risk script splits entire simulator seeds between training and validation. The YOLO script
generates geometric hazard scenes with generated boxes, trains `yolov8n` from random initialization,
and validates on separately seeded scenes. Both save a `.metrics.json` report and explicitly mark
their artifacts `deployable: false`. These metrics only show that the synthetic pipelines execute;
they are not estimates of performance on Unreal camera output, aerial imagery, or real disasters.

### Recorded baseline results

| Model | Synthetic evaluation split | Results | Interpretation |
|---|---|---|---|
| LSTM risk | 13 train seeds, 3 held-out seeds; 6,282 validation windows; 3-day horizon | Flood precision/recall/F1 at 0.5: 0.289/0.898/0.437; Brier 0.182. Fire: 0.290/0.963/0.445; Brier 0.123. | Low precision means many false alarms, even on data from the same generator. Not suitable for operational alerting. |
| YOLOv8n | 600 generated train images; 200 independently seeded validation images; 5 geometric classes | Precision 0.992; recall 1.000; mAP50 0.995; mAP50-95 0.783. | Generated shapes and labels are intentionally simple. These scores say nothing about real-image detection quality. |

These are the recorded outputs from one seed/configuration, not stable performance guarantees.
The checkpoint and sidecar report are written to `models/`; the scripts above regenerate them.

## Refinement and promotion checklist

Do not tune or promote a model using these synthetic scores alone. A candidate is ready for a
separate validation review only after the following evidence is available:

1. **Dataset audit:** retain source/run identifiers, sensor coverage, label counts, image dimensions,
   missing-data rates, and the exact train/validation/test assignment. For YOLO, visually inspect
   sampled frames alongside their boxes and check label geometry.
2. **Leakage-resistant evaluation:** keep entire scenario runs or seeds together. Reserve a final
   test set that is not used for feature decisions, thresholds, or hyperparameter selection.
3. **Relevant baselines:** compare the risk model against prevalence and simple threshold/persistence
   baselines; compare YOLO against a no-detection baseline. Report per-hazard results and sample
   counts, not only aggregate metrics.
4. **Decision-quality analysis:** select alert thresholds on validation data for an explicitly
   agreed false-alarm/miss trade-off. Report precision-recall curves and calibration for risk;
   include per-class precision, recall, and mAP at stated IoU thresholds for detection.
5. **External validation:** evaluate on held-out Unreal runs and then independently labeled,
   representative aerial imagery and field sensor data. Document domain differences and failure
   cases before considering any operational use.
6. **Release controls:** version the dataset, code/configuration, checkpoint, and metrics together.
   Keep synthetic weights marked non-deployable and do not connect them to alert thresholds or
   flight behavior.
