"""Builds bench/peakrss.c once and runs commands under it to get an honest peak RSS.

On Linux a process's ru_maxrss keeps the high-water mark of the memory it had before exec,
so wait4 straight from Python reports Python's own RSS for every child. peakrss.c forks a
fresh child from a tiny process, so the number belongs to the command alone."""
import os, pathlib, shutil, subprocess, tempfile

_helper = None

def helper():
    global _helper
    if _helper is None:
        source = pathlib.Path(__file__).with_name('peakrss.c')
        compiler = os.environ.get('CC') or shutil.which('cc') or shutil.which('clang') or shutil.which('gcc')
        if not compiler: raise RuntimeError('peak RSS needs a C compiler (set CC)')
        out = pathlib.Path(tempfile.mkdtemp(prefix='peakrss-')) / 'peakrss'
        subprocess.run([compiler, '-O2', '-o', str(out), str(source)], check=True)
        # The first run of a new binary is slow on macOS (about 100 ms); keep it out of every timing.
        subprocess.run([str(out), os.devnull, 'true'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        _helper = str(out)
    return _helper

def run(command, cwd=None, stdout=None, env=None):
    """Runs command (an argv list, no shell). Returns (exit code, seconds, peak RSS bytes, stderr bytes).
    The helper times the command from fork to reap, so its own start-up is not counted."""
    exe = helper()
    with tempfile.TemporaryFile() as err, tempfile.NamedTemporaryFile(prefix='peakrss-', suffix='.txt') as report:
        proc = subprocess.run([exe, report.name, *command], cwd=cwd, stdout=stdout, stderr=err, env=env)
        err.seek(0); errors = err.read()
        text = pathlib.Path(report.name).read_text().split()
    if proc.returncode == 125 or len(text) != 2:
        raise RuntimeError(f'peakrss could not measure {command[0]}: {errors.decode(errors="replace")[-300:]}')
    return proc.returncode, float(text[1]), int(text[0]), errors
