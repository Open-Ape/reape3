"""Checks the IPU model against FFmpeg.

    python ipu_reference.py --ffmpeg <ffmpeg executable> --test <ps2_ipu_reference_test executable> --work <dir>

For each configuration below, FFmpeg encodes a synthetic, noisy test picture (FFmpeg's own `testsrc2` source, so
no game data is involved) as an intra-only MPEG video stream and decodes it again to raw yuv420p. The test
program then decodes the same stream with the IPU model and compares every sample.

The last step repeats one configuration with the quantiser matrix loaded in the wrong order; the test program
must reject that, which shows the comparison is able to fail.
"""
import argparse
import os
import subprocess
import sys

MATRIX = ','.join(str(min(255, 8 + 4 * column + 9 * row)) for row in range(8) for column in range(8))

CONFIGS = [
    # name, codec, extra encoder options
    ('mpeg2-q2', 'mpeg2video', ['-q:v', '2']),
    ('mpeg2-q1-intravlc', 'mpeg2video', ['-q:v', '1', '-intra_vlc', '1']),
    ('mpeg2-q10-intravlc', 'mpeg2video', ['-q:v', '10', '-intra_vlc', '1']),
    ('mpeg2-q20-nonlinear', 'mpeg2video', ['-q:v', '20', '-qmax', '28', '-non_linear_quant', '1']),
    ('mpeg2-q3-nonlinear', 'mpeg2video', ['-q:v', '3', '-qmax', '28', '-non_linear_quant', '1']),
    ('mpeg2-q4-altscan-fielddct', 'mpeg2video', ['-q:v', '4', '-alternate_scan', '1', '-flags', '+ildct']),
    ('mpeg2-q3-dc10', 'mpeg2video', ['-q:v', '3', '-dc', '10']),
    ('mpeg2-q5-matrix', 'mpeg2video', ['-q:v', '5', '-intra_matrix', MATRIX]),
    ('mpeg1-q3', 'mpeg1video', ['-q:v', '3']),
    ('mpeg1-q1', 'mpeg1video', ['-q:v', '1']),
]


def run(command):
    return subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--ffmpeg', required=True)
    parser.add_argument('--test', required=True)
    parser.add_argument('--work', required=True)
    args = parser.parse_args()
    os.makedirs(args.work, exist_ok=True)
    failures = 0
    for name, codec, options in CONFIGS:
        stream = os.path.join(args.work, name + ('.m1v' if codec == 'mpeg1video' else '.m2v'))
        decoded = os.path.join(args.work, name + '.yuv')
        encode = run([args.ffmpeg, '-y', '-hide_banner', '-loglevel', 'error', '-f', 'lavfi', '-i',
                      'testsrc2=size=96x64:rate=25,noise=alls=60:allf=t', '-frames:v', '3', '-c:v', codec,
                      '-g', '1', '-bf', '0', '-pix_fmt', 'yuv420p'] + options +
                     ['-f', 'mpeg1video' if codec == 'mpeg1video' else 'mpeg2video', stream])
        if encode.returncode != 0:
            print(name, 'ENCODE FAILED', encode.stdout.strip())
            failures += 1
            continue
        decode = run([args.ffmpeg, '-y', '-hide_banner', '-loglevel', 'error', '-i', stream, '-f', 'rawvideo',
                      '-pix_fmt', 'yuv420p', decoded])
        if decode.returncode != 0:
            print(name, 'DECODE FAILED', decode.stdout.strip())
            failures += 1
            continue
        result = run([args.test, stream, decoded])
        print('%-28s exit=%d  %s' % (name, result.returncode, ' | '.join(result.stdout.strip().splitlines())))
        failures += result.returncode != 0

    # The comparison must be able to fail: same stream, matrix loaded in the wrong order.
    stream = os.path.join(args.work, 'mpeg2-q5-matrix.m2v')
    decoded = os.path.join(args.work, 'mpeg2-q5-matrix.yuv')
    result = run([args.test, stream, decoded, '--raster-matrix'])
    rejected = result.returncode != 0 and 'more than the tolerance' in result.stdout
    print('%-28s exit=%d  %s' % ('wrong-matrix-order (must fail)', result.returncode,
                                 ' | '.join(result.stdout.strip().splitlines())))
    if not rejected:
        print('the deliberately wrong run was NOT rejected')
        failures += 1
    print('RESULT', 'ok' if failures == 0 else 'FAILED (%d)' % failures)
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
