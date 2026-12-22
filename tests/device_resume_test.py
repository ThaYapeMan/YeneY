"""Run the production resume functions with simulated device/LMS boundaries."""
from pathlib import Path
import subprocess
import os
import tempfile
tempfile.tempdir = (os.environ.get('TMPDIR') or '/var/tmp')

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / "src/yeney.cpp").read_text()


def production_function(signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


# Extract, rather than duplicate, the production control flow. The fixture
# supplies only external state, network calls, and status/HTTP observations.
bodies = "\n\n".join(production_function(signature) for signature in (
    "static void setLmsPaused(",
    "std::string SqueezeBoxURL(unsigned stream_id)",
    "static bool alreadyPlayingCurrentStream(unsigned stream)\n",
    "static void shadowStreamWrite(",
    "static bool PlaySqueezeBoxLocked(unsigned stream_id, bool resetPosition)\n",
    'extern "C" void new_squeezebox_stream_id(',
    "static void dispatchDeferredStop(",
    "static void dispatchStreamStart(",
    "static void dispatchTransportIntent(",
    'extern "C" void yeney_transport(',
    "static bool ObserveSpeakerOwnership(",
    "static void ObserveDeviceTransport(",
    "void ResumeSqueezeBox(",
    "void refreshStatus(",
))
with tempfile.TemporaryDirectory(prefix="sonos-device-resume-") as directory:
    directory = Path(directory)
    (directory / "production_resume.inc").write_text(bodies)
    executable = directory / "device-resume-test"
    subprocess.run([
        "g++", "-g", "-O2", "-Wall", "-Wextra", '-I', str(ROOT / 'src'), '-I', str(ROOT / 'build'), "-I", str(ROOT),
        "-I", str(directory), str(ROOT / "tests/device_resume_fixture.cpp"),
        str(ROOT / "tests/timing_activity_stub.cpp"), str(ROOT / "src/upnp/xml.cpp"),
        "-o", str(executable), "-lpthread", "-lcrypto",
    ], check=True)
    for mode in ("stop", "pause"):
        subprocess.run([str(executable)], check=True,
                       env={**os.environ, "YENEY_PAUSE": mode})

    subprocess.run([str(executable), "foreign"], check=True)
