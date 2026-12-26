"""A delivered photo scan cannot depend on an open diagnostic channel."""
import os
import subprocess
import sys


def main(test_executable):
    """Keep the runner's diagnostics separate from the simulated library.

    Only the fixture inherits the broken pipe and the normal SIGPIPE disposition.
    The selected test verifies the scan, a failed observer and a later session.
    """
    read_end, write_end = os.pipe()
    os.close(read_end)
    try:
        result = subprocess.run(
            [test_executable, "notificationsAndTransportCannotRetireTheNextSession"],
            stderr=write_end, restore_signals=True,
            env=dict(os.environ, QT_FORCE_STDERR_LOGGING="1"),
            check=False, timeout=70,
        )
    finally:
        os.close(write_end)
    if result.returncode:
        raise SystemExit(f"Scan completion stopped with exit code {result.returncode}")


if __name__ == "__main__":
    main(sys.argv[1])
