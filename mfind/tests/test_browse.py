import fcntl, os, pathlib, pty, re, select, struct, subprocess, sys, tempfile, termios, time
binary = str(pathlib.Path(sys.argv[1]).resolve())
ANSI = re.compile(rb'\x1b\[[0-9;?]*[A-Za-z]')

with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); (root / 'src').mkdir()
    (root / 'keywords.txt').write_text('foo\nbar\n')
    (root / 'src' / 'a.txt').write_text('first foo\nmiddle\nsecond foo\n')
    (root / 'src' / 'b.txt').write_text('bar\n')
    editor = root / 'editor.sh'
    editor.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > "$(dirname "$0")/opened"\n'); editor.chmod(0o755)

    # Not a terminal: clear error.
    r = subprocess.run([binary, 'src', '--browse'], cwd=root, capture_output=True, text=True, timeout=5)
    assert r.returncode == 2 and 'interactive terminal' in r.stderr, r
    r = subprocess.run([binary, 'src', '--browse', '--watch'], cwd=root, capture_output=True, text=True, timeout=5)
    assert r.returncode == 2 and 'cannot be combined' in r.stderr, r

    pid, fd = pty.fork()
    if pid == 0:
        os.chdir(root)
        os.environ.update({'EDITOR': str(editor), 'TERM': 'xterm'}); os.environ.pop('VISUAL', None)
        os.execv(binary, [binary, 'src', '--browse', '--poll-ms', '100', '--color', 'never'])
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack('HHHH', 20, 100, 0, 0))
    buffer = b''

    def screen_after(predicate, what, timeout=5):
        """Reads output until the latest frame satisfies predicate."""
        global buffer
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if select.select([fd], [], [], 0.05)[0]:
                try: buffer += os.read(fd, 65536)
                except OSError: break
            frames = buffer.split(b'\x1b[H')
            last = ' '.join(ANSI.sub(b'', frames[-1]).decode('utf-8', 'replace').split()) if frames else ''
            if predicate(last): return last
        raise AssertionError(f'Timed out waiting for {what}; last frame:\n{last}')

    def drain(seconds):
        # Keep reading the pty: macOS pty buffers are small, and a full buffer blocks the browser's redraws.
        global buffer
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if select.select([fd], [], [], 0.02)[0]:
                try: buffer += os.read(fd, 65536)
                except OSError: return

    def send(keys): os.write(fd, keys.encode()); drain(0.15)

    try:
        s = screen_after(lambda f: '3 matches in 2 files' in f, 'initial results')
        assert 'src/a.txt 2' in s and 'src/b.txt 1' in s and '>1 first foo' in s, s
        send('n'); screen_after(lambda f: '>3 second foo' in f, 'next match')
        send('n'); screen_after(lambda f: '>1 bar' in f, 'next match crosses into the next file')
        send('k'); screen_after(lambda f: '>1 first foo' in f, 'previous file')
        send('/bar\r'); screen_after(lambda f: 'filter: bar' in f and '1 matches in 1 files' in f, 'filter applied')
        send('\x1b'); time.sleep(0.1); screen_after(lambda f: '3 matches in 2 files' in f and 'filter:' not in f, 'filter cleared')
        (root / 'src' / 'c.txt').write_text('new foo\n')
        screen_after(lambda f: '4 matches in 3 files' in f and '+1 added' in f and '+src/c.txt 1' in f, 'live update')
        send('j'); send('\r')  # selection stayed on b.txt after the filter, so j moves to c.txt
        deadline = time.monotonic() + 5
        while not (root / 'opened').exists() and time.monotonic() < deadline: drain(0.05)
        assert (root / 'opened').read_text().split() == ['+1', 'src/c.txt'], (root / 'opened').read_text()
        screen_after(lambda f: 'Scout browse' in f, 'redraw after editor')
        send('q')
        _, status = os.waitpid(pid, 0)
        assert os.waitstatus_to_exitcode(status) == 0
    finally:
        try: os.kill(pid, 9)
        except ProcessLookupError: pass
        os.close(fd)
print('Interactive browse tests passed')
