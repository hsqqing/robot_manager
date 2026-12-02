#!/usr/bin/env python3
"""Small gRPC client for supervised robot-manager bring-up.

The client reads state by default. Motion requires --movej and six joint angles.
It keeps the control lease alive and sends a controlled stop during cleanup.
"""

import argparse
import sys
import threading
import time
import uuid

import grpc

from robot.v1 import common_pb2, lease_pb2
from robot.v1 import robot_pb2 as pb
from robot.v1 import robot_pb2_grpc as pb_grpc


TERMINAL = {
    pb.COMMAND_STATE_SUCCEEDED,
    pb.COMMAND_STATE_FAILED,
    pb.COMMAND_STATE_CANCELLED,
    pb.COMMAND_STATE_TIMED_OUT,
    pb.COMMAND_STATE_STOPPED,
}


def wait_command(stub, robot_id, command_id, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        # 收到 command_id 后仍需轮询至终态，核对状态码并输出厂商错误码供诊断。
        result = stub.GetCommand(
            pb.GetCommandRequest(robot_id=robot_id, command_id=command_id),
            timeout=3,
        )
        if result.state in TERMINAL:
            if not result.HasField("result"):
                raise RuntimeError(f"terminal command {command_id} is missing its result")
            if (result.state == pb.COMMAND_STATE_SUCCEEDED) != (result.result.code == 0):
                raise RuntimeError(f"command {command_id} state and result disagree")
            print(
                f"command={result.command_id} state={pb.CommandState.Name(result.state)} "
                f"code={result.result.code} vendor_code={result.result.vendor_code} "
                f"message={result.result.message!r}"
            )
            return result
        if result.state not in (pb.COMMAND_STATE_QUEUED, pb.COMMAND_STATE_RUNNING):
            raise RuntimeError(f"command {command_id} has unknown state {result.state}")
        if result.HasField("result"):
            raise RuntimeError(f"unfinished command {command_id} has a result")
        print(f"command={result.command_id} state={pb.CommandState.Name(result.state)}")
        time.sleep(0.1)
    raise TimeoutError(f"command {command_id} did not finish")


def wait_control_state(stub, robot_id, timeout, require_servo=False):
    deadline = time.monotonic() + timeout
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("timed out waiting for the controller state")
        state = stub.GetState(pb.GetStateRequest(robot_id=robot_id), timeout=min(3, remaining))
        if (state.connected and not state.state_stale and state.api_control
                and (not require_servo or state.servo_on)):
            return
        time.sleep(0.05)


def renew_loop(stub, args, lease_id, stop_event):
    # 毫秒换算为秒后取租期的三分之一，给网络往返和调度留出时间。
    while not stop_event.wait(args.lease_ttl_ms / 3000.0):
        try:
            lease = stub.RenewControlLease(
                lease_pb2.RenewControlLeaseRequest(
                    robot_id=args.robot_id,
                    client_id=args.client_id,
                    lease_id=lease_id,
                ),
                timeout=2,
            )
            print(f"lease renewed, expires_in_ms={lease.expires_in_ms}")
        except grpc.RpcError as error:
            print(f"lease renewal failed: {error.details()}", file=sys.stderr)
            stop_event.set()


def run(args):
    channel = grpc.insecure_channel(args.endpoint)
    stub = pb_grpc.RobotControlServiceStub(channel)
    lease_id = None
    session_key = uuid.uuid4().hex
    renew_stop = threading.Event()
    renew_thread = None

    def context(action):
        return pb.CommandContext(
            robot_id=args.robot_id, client_id=args.client_id, lease_id=lease_id,
            idempotency_key=f"{session_key}-{action}", timeout_ms=args.command_timeout_ms,
        )

    def execute(method, request):
        accepted = method(request, timeout=5)
        result = wait_command(stub, args.robot_id, accepted.command_id, args.timeout)
        if result.state != pb.COMMAND_STATE_SUCCEEDED:
            raise RuntimeError(result.result.message or pb.CommandState.Name(result.state))

    try:
        state = stub.GetState(pb.GetStateRequest(robot_id=args.robot_id), timeout=5)
        print(
            f"robot={state.robot_id} model={state.controller_model} "
            f"lifecycle={pb.LifecycleState.Name(state.lifecycle)} "
            f"connected={state.connected} servo={state.servo_on} "
            f"moving={state.moving} stale={state.state_stale}"
        )
        if not state.connected or state.state_stale:
            raise RuntimeError("robot is disconnected or state is stale")
        if not args.movej:
            return

        lease = stub.AcquireControlLease(
            lease_pb2.AcquireControlLeaseRequest(
                robot_id=args.robot_id, client_id=args.client_id
            ),
            timeout=5,
        )
        lease_id = lease.lease_id
        renew_thread = threading.Thread(
            target=renew_loop, args=(stub, args, lease_id, renew_stop), daemon=True
        )
        renew_thread.start()

        execute(stub.AcquireApiControl, context("acquire-control"))
        wait_control_state(stub, args.robot_id, args.timeout)
        execute(stub.PowerOn, context("power-on"))
        wait_control_state(stub, args.robot_id, args.timeout, require_servo=True)
        execute(stub.SetSpeed, pb.SetSpeedRequest(context=context("speed"), ratio=args.speed))
        execute(stub.MoveJ, pb.MoveJRequest(
            target=common_pb2.JointTarget(
                position=common_pb2.JointPosition(degrees=args.movej),
                tool_name=args.tool, work_object_name=args.work_object,
            ),
            profile=common_pb2.JointMotionProfile(speed_percent=args.speed, blend=0.0),
            context=context("movej"),
        ))
        print("MoveJ completed")
    except (grpc.RpcError, TimeoutError, RuntimeError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    finally:
        renew_stop.set()
        if renew_thread:
            renew_thread.join(timeout=2)
        if lease_id:
            try:
                state = stub.GetState(pb.GetStateRequest(robot_id=args.robot_id), timeout=2)
                if state.moving:
                    accepted = stub.Stop(
                        pb.StopRequest(context=context("stop"), mode=pb.STOP_MODE_CONTROLLED),
                        timeout=5,
                    )
                    wait_command(stub, args.robot_id, accepted.command_id, 10)
                accepted = stub.ReleaseApiControl(context("release-control"), timeout=5)
                wait_command(stub, args.robot_id, accepted.command_id, 10)
                stub.ReleaseControlLease(
                    lease_pb2.ReleaseControlLeaseRequest(
                        robot_id=args.robot_id,
                        client_id=args.client_id,
                        lease_id=lease_id,
                    ),
                    timeout=5,
                )
            except (grpc.RpcError, TimeoutError, RuntimeError) as error:
                print(f"cleanup failed: {error}", file=sys.stderr)
        channel.close()
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--endpoint", default="127.0.0.1:50051")
    parser.add_argument("--robot-id", required=True)
    parser.add_argument("--client-id", default="python-debug-client")
    parser.add_argument("--movej", nargs=6, type=float, metavar="J", help="six joint angles in degrees")
    parser.add_argument("--speed", type=int, default=10)
    parser.add_argument("--tool", default="tool0")
    parser.add_argument("--work-object", default="wobj0")
    parser.add_argument("--timeout", type=float, default=60)
    parser.add_argument("--command-timeout-ms", type=int, default=30000)
    parser.add_argument("--lease-ttl-ms", type=int, default=3000)
    args = parser.parse_args()
    if not 1 <= args.speed <= 100:
        parser.error("--speed must be in [1, 100]")
    return run(args)


if __name__ == "__main__":
    sys.exit(main())
