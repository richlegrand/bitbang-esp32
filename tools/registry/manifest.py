"""Write a component's registry manifest from its in-repo one.

    manifest.py <in.yml or -> <out.yml> --version V --namespace NS
                --description D --license L --url U --targets esp32,esp32s3
                [--dep 'name: spec-as-yaml' ...]

In the repo, components that live side by side depend on each other by
path (path: ../kvs_utils). Published, each such dependency becomes the same
component in our namespace at this release's version. A registry component
with a local stand-in (override_path) becomes the registry's own. Everything
else about a dependency -- public, rules, a registry component's own version
range -- is kept as written. --dep adds or replaces a dependency, as YAML.
"""
import argparse
import os
import sys

import yaml


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('src')
    ap.add_argument('out')
    ap.add_argument('--version', required=True)
    ap.add_argument('--namespace', required=True)
    ap.add_argument('--description', required=True)
    ap.add_argument('--license', required=True)
    ap.add_argument('--url', required=True)
    ap.add_argument('--targets', required=True)
    ap.add_argument('--dep', action='append', default=[])
    a = ap.parse_args()

    old = {}
    if a.src != '-' and os.path.exists(a.src):
        with open(a.src, encoding='utf-8') as f:
            old = yaml.safe_load(f) or {}

    deps = {}
    for name, spec in (old.get('dependencies') or {}).items():
        if isinstance(spec, dict) and 'override_path' in spec and '/' in name:
            # A registry component with a local stand-in: published, the
            # registry's own.
            deps[name] = {k: v for k, v in spec.items() if k != 'override_path'}
        elif isinstance(spec, dict) and 'path' in spec:
            local = os.path.basename(os.path.normpath(spec['path']))
            new = {k: v for k, v in spec.items() if k not in ('path', 'override_path', 'version')}
            new['version'] = a.version
            deps[f'{a.namespace}/{local}'] = new
        elif name == 'idf':
            continue
        else:
            deps[name] = spec
    deps = {'idf': '>=5.5', **deps}
    for d in a.dep:
        deps.update(yaml.safe_load(d))

    out = {
        'version': a.version,
        'description': a.description,
        'license': a.license,
        'url': a.url,
        'repository': a.url + '.git',
        'targets': a.targets.split(','),
        'dependencies': deps,
    }
    with open(a.out, 'w', encoding='utf-8') as f:
        yaml.safe_dump(out, f, sort_keys=False)


if __name__ == '__main__':
    sys.exit(main())
