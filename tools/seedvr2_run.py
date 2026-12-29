"""Runs SeedVR2's inference_cli.py with less memory: python seedvr2_run.py <SeedVR2 repo> <its arguments>

Windows counts the video memory of a program as if it were normal memory, so on a PC with a small page file that is
what runs out first. SeedVR2 copies its model from the card to normal memory, just to delete it or to keep it for a next part, and with the
compressed models that copy crashes; here it only deletes it. So give it one part at a time, without --chunk_size."""
import gc
import os
import runpy
import sys

repo = os.path.abspath(sys.argv[1])
os.chdir(repo)
sys.path.insert(0, repo)

import torch  # noqa: E402
from src.core import generation_phases  # noqa: E402

# SEEDVR2_CARD_GB: the most PyTorch may take on the card; at that point it reuses what it has set aside
limit = float(os.environ.get("SEEDVR2_CARD_GB", 0))


def card_limit(gb):
    if limit:
        torch.cuda.set_per_process_memory_fraction(min(1.0, gb * 2**30 / torch.cuda.get_device_properties(0).total_memory))


card_limit(limit)
model_step = generation_phases.upscale_all_batches


def upscale(*args, **values):  # the model itself cannot do with less, and normal memory is hardly used meanwhile
    card_limit(limit + 2.5)
    try:
        return model_step(*args, **values)
    finally:
        gc.collect()
        torch.cuda.empty_cache()
        card_limit(limit)


generation_phases.upscale_all_batches = upscale


def cleanup(runner, debug=None, cache_model=False):
    if runner is not None:
        runner.dit = None
        runner._blockswap_active = False  # set even when no block is swapped
        for name in ("_dit_compile_args", "_dit_block_swap_config", "_dit_attention_mode"):
            if hasattr(runner, name):
                delattr(runner, name)
        for name in ("_dit_checkpoint", "_dit_dtype_override", "sampler", "sampling_timesteps", "schedule"):
            setattr(runner, name, None)
    gc.collect()
    torch.cuda.empty_cache()


generation_phases.cleanup_dit = cleanup

finish = generation_phases.postprocess_all_batches


def postprocess(*args, **values):  # gives back what the decoder had set aside on the card
    gc.collect()
    torch.cuda.empty_cache()
    return finish(*args, **values)


generation_phases.postprocess_all_batches = postprocess
sys.argv = [os.path.join(repo, "inference_cli.py"), *sys.argv[2:]]
runpy.run_path(sys.argv[0], run_name="__main__")
