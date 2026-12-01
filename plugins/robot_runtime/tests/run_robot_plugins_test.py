"""Run an integration test against a dedicated loopback mock robot-manager."""
import os
from pathlib import Path
import socket
from string import Template
import subprocess
import sys
import tempfile
import time


def main():
    manager, test, *test_args = sys.argv[1:]
    env = os.environ.copy()
    for key in ("ROBOT_GRPC_CA_FILE", "ROBOT_GRPC_CLIENT_CERT_FILE",
                "ROBOT_GRPC_CLIENT_KEY_FILE"):
        env.pop(key, None)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    endpoint = f"127.0.0.1:{port}"
    robot_id = f"plugin-test-{port}"
    template = Template(Path(__file__).with_name("mock.yaml").read_text())
    config = template.substitute(endpoint=endpoint, robot_id=robot_id)
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "robot.yaml"
        path.write_text(config)
        with subprocess.Popen([manager, "--config", str(path)], env=env) as server:
            try:
                deadline = time.monotonic() + 10
                while True:
                    if server.poll() is not None:
                        raise RuntimeError("mock robot-manager exited during startup")
                    try:
                        with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                            break
                    except OSError:
                        if time.monotonic() >= deadline:
                            raise TimeoutError("mock robot-manager did not start")
                        time.sleep(0.05)
                subprocess.run([test, endpoint, robot_id, *test_args],
                               check=True, timeout=30, env=env)
            finally:
                server.terminate()
                try:
                    server.wait(timeout=7)
                except subprocess.TimeoutExpired:
                    server.kill()


if __name__ == "__main__":
    main()
