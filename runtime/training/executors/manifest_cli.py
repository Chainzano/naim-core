"""Build ready executor manifests for a pinned release image."""
import argparse
import json
from pathlib import Path

from executor_runtime import validate_manifest
from executors.core_manifest import build as files
from executors.search_manifest import build as search
from executors.speech_plan import build as speech
from executors.acceptance_manifest import build as acceptance
from executors.framework_manifests import huggingface, tabular, reinforcement, forecasting, diffusion, video
from executors.speech_manifest import build as speech_executor
from executors.framework_plans import with_saved_model_plans


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image',required=True)
    parser.add_argument('--catalogue',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--pack', choices=['files', 'hf', 'speech', 'tabular', 'reinforcement', 'forecasting', 'diffusion', 'video'], default='files')
    arguments = parser.parse_args()
    raw = arguments.catalogue.read_text()
    catalogue = json.loads(raw[raw.index('(')+1:raw.rindex(')CATALOG')])
    core = files(arguments.image)
    core['plans'].extend(speech(catalogue, trials) for trials in [1,2,3,4,8])
    arguments.output.mkdir(parents=True,exist_ok=True)
    manifests = {'files': lambda:[core, search(arguments.image), acceptance(arguments.image)],
                 'hf': lambda:huggingface(arguments.image),
                 'speech': lambda:[speech_executor(arguments.image, catalogue)],
                 'tabular': lambda:[tabular(arguments.image)],
                 'reinforcement': lambda:[reinforcement(arguments.image)],
                 'forecasting': lambda:[forecasting(arguments.image)],
                 'diffusion': lambda:[diffusion(arguments.image)],
                 'video': lambda:[video(arguments.image)]}[arguments.pack]()
    for manifest in manifests:
        with_saved_model_plans(manifest)
        validate_manifest(manifest)
        target = arguments.output / (manifest['id']+'.json')
        target.write_text(json.dumps(manifest,ensure_ascii=False,indent=2)+'\n')
        print(target.name)


if __name__ == '__main__': main()
