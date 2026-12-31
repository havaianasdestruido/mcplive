#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2023 Jean-Baptiste Mardelle <jb@kdenlive.org>
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import os
import sys
import requests
import whisper


def main(**kwargs):
    kwargs_def = {
        'task': '',
        'model': '',
        'url': '',
        'download_root': ''
    }
    assert all(k in kwargs_def for k in kwargs), f"Invalid kwargs: {kwargs.keys()}"
    kwargs = {**kwargs_def, **kwargs}
    task = kwargs['task']
    if task == "list":
        models = whisper.available_models()
        for m in models:
            url = whisper._MODELS[m]
            print(m + " : " + url, flush=True)
        default = os.path.join(os.path.expanduser("~"), ".cache")
        root = os.path.join(os.getenv("XDG_CACHE_HOME", default), "whisper")
        print("root_folder : " + root, flush=True)
    elif task == "size":
        model = kwargs['model']
        if model == '':
            print('Please give a model name', flush=True)
            # Abort
            sys.exit(2)

        url = whisper._MODELS.get(model, '')
        if url == '':
            print('Cannot find url for model name', flush=True)
            # Abort
            sys.exit(2)
        default = os.path.join(os.path.expanduser("~"), ".cache")
        root = os.path.join(os.getenv("XDG_CACHE_HOME", default), "whisper")
        download_target = os.path.join(root, os.path.basename(url))
        if os.path.exists(download_target) and os.path.isfile(download_target):
            # model is already downloaded
            print(model + " : 0", flush=True)
        else:
            resp = requests.get(url, stream=True, timeout=30)
            if resp.status_code != 200:
                # not ok, not found or maybe offline
                print(model + " : -1", flush=True)
            else:
                size = resp.headers.get("Content-length")
                print(model + " : " + str(size), flush=True)
    elif task == "download":
        # Security (Fase 14/a16): never download a caller-supplied URL.
        # Only the canonical URL of a known model may be fetched, so a
        # tampered argument/config cannot point the .pt download (later
        # torch.load'ed) at an attacker host or a plain-http mirror.
        # whisper._download itself verifies the SHA-256 embedded in the
        # canonical URL path before keeping the file.
        model = kwargs['model']
        url = whisper._MODELS.get(model, '')
        path = kwargs['download_root']
        if url == '' or path == '':
            print('Please give a known model name and a path', flush=True)
            sys.exit(2)
        if kwargs['url'] not in ('', url):
            print('Refusing non-canonical model url', flush=True)
            sys.exit(2)
        if not url.startswith('https://'):
            print('Refusing non-https model url', flush=True)
            sys.exit(2)
        whisper._download(url, path, False)
    else:
        print("Usage:", flush=True)
        print("task=list : list available models", flush=True)

    sys.stdout.flush()
    return 0


if __name__ == "__main__":
    sys.exit(main(**dict(arg.split('=', 1) for arg in sys.argv[1:] if '=' in arg)))
