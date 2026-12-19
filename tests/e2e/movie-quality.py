# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
"""Compare Air's marked movie pixels with their exact source frames.

python3 Tests/E2E/movie-quality.py MOVIE.mp4 RECEIVER.json [...]
Run on the host Mac with Swift and ffmpeg. AVFoundation decodes the original
frame and Core Graphics converts it to the same sRGB space as Air's canvas.
The 4K desktop is normalized to the 720p source before comparison.
"""
import argparse
import base64
import json
import re
import statistics
import subprocess
import tempfile
from pathlib import Path

WIDTH, HEIGHT = 1280, 720


def decode_gray(path):
    color = 'scale=out_range=pc:out_color_matrix=bt709'
    return subprocess.run(['ffmpeg', '-nostdin', '-hide_banner', '-loglevel', 'error',
        '-threads', '1', '-i', str(path), '-frames:v', '1', '-filter_threads', '1',
        '-vf', color + ',format=gray', '-threads', '1', '-f', 'rawvideo', 'pipe:1'],
        check=True, capture_output=True).stdout


def movie_id(gray):
    assert len(gray) == WIDTH * HEIGHT
    cells = [gray[WIDTH * 24 + 22 + 12*i] for i in range(12)]
    if cells[0] < 185 or cells[-1] > 70:
        raise ValueError(f'Invalid movie marker {cells}')
    return sum((cell > 128) << bit for bit, cell in enumerate(cells[1:11]))


def compare(clip, log, temp):
    result = json.loads(log.read_text())
    rows = []
    indices = sorted({shot['index'] for shot in result['qualityShots']})
    subprocess.run([str(temp/'reference'), str(clip), str(temp), *map(str,indices)],
                   check=True, stdout=subprocess.DEVNULL)
    for shot in result['qualityShots']:
        index = shot['index']
        image = temp/'viewer.png'
        image.write_bytes(base64.b64decode(shot['png'], validate=True))
        src = decode_gray(temp/f'{index}.png')
        remote = decode_gray(image)
        if movie_id(src) != index or movie_id(remote) != index:
            raise ValueError(f'Frame mismatch at {index}: {movie_id(src)}, {movie_id(remote)}')
        raw = ['-f','rawvideo','-pixel_format','gray','-video_size',f'{WIDTH}x{HEIGHT - 40}']
        for pixels, name in [(src,'source'), (remote,'viewer')]:
            # Remove marker strip before measuring the movie.
            (temp/name).write_bytes(pixels[40*WIDTH:])
        ffmpeg = subprocess.run(['ffmpeg','-nostdin','-hide_banner','-filter_complex_threads','1',
            *raw,'-i',str(temp/'source'),*raw,'-i',str(temp/'viewer'),'-filter_complex',
            '[0:v]split[a][b];[1:v]split[c][d];[a][c]ssim[x];[b][d]psnr[y]',
            '-map','[x]','-map','[y]','-threads','1','-f','null','-'],
            capture_output=True, text=True, check=True)
        ssim = re.search(r'All:([\d.]+)', ffmpeg.stderr)
        psnr = re.search(r'average:([\d.]+|inf)', ffmpeg.stderr)
        rows.append(dict(index=index, target=shot.get('target'), ssim=float(ssim[1]), psnrDb=float(psnr[1])))
    if not rows:
        raise ValueError('No marked movie quality samples captured')
    ssim_values = [r['ssim'] for r in rows]
    db = [r['psnrDb'] for r in rows]
    stats = result['stats']
    t1,t2 = (min(stats,key=lambda x:abs(x['timeMs']-t)) for t in
             (result['startEpochMs'],result['endEpochMs']))
    a,b = t1['receiver'],t2['receiver']
    num = b['framesDecoded']-a['framesDecoded']
    qp = (b['qpSum']-a['qpSum'])/num if num and a.get('qpSum') is not None and b.get('qpSum') is not None else None
    bitrate = (b['bytesReceived']-a['bytesReceived'])*8/(t2['timeMs']-t1['timeMs'])/1000
    return dict(label=result['label'], codec=t2['codec']['mimeType'],
        width=b['frameWidth'], height=b['frameHeight'], receiveMbps=round(bitrate,2), qp=round(qp,1) if qp is not None else None,
        medianSSIM=round(statistics.median(ssim_values),3), medianPSNRdB=round(statistics.median(db),2), samples=rows)


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('clip', type=Path)
    cli.add_argument('logs', nargs='+', type=Path)
    args = cli.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        subprocess.run(['swiftc','-parse-as-library', str(Path(__file__).with_name('movie-reference.swift')),
                        '-o',str(Path(directory)/'reference')], check=True)
        for log in args.logs:
            print(json.dumps(compare(args.clip, log, Path(directory))))
