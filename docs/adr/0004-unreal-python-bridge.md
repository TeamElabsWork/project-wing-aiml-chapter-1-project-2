# ADR-0004: Unreal <-> Python bridge

Status: implemented for closed-loop control of the Plan 1 local simulation.

The initial proposal was a transport-neutral JSON-lines `UnrealDrone` adapter, with a matching
Unreal TCP command server left as follow-up work. The current Unreal project does not expose that
server, so the TCP adapter is not the supported Unreal control path.

For closed-loop control of the Unreal simulation, the supported path is the sequenced
file-based bridge under `Simulation/AgentBridge/`. Python's `UnrealAgentBridge` and
`UnrealDroneEnv` write bounded actions and wait for matching session/step observations. Unreal
advances simulation time, returns the resulting observation and reward, and expires external
control if renewals stop, handing the drone back to its return mission.

For training, the same messages can also travel over a loopback socket, one JSON object per line
(`-AeroBridgePort`, `UnrealAgentBridge(port=...)`). It is off unless requested, listens on 127.0.0.1 only,
and removes the file exchange that took most of each step.

The existing TCP `UnrealDrone` remains a separate optional boundary; it requires a matching server
before it can control Unreal. This decision does not select ROS 2 or PX4, provide a flight-control
stack, or establish real-flight safety. Those choices remain deferred until the flight stack and
its supported runtime are selected.
