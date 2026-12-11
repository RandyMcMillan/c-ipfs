#pragma once

/**
 * Fractal XOR-parity packetize / reconstruct.
 * Usage: c-ipfs fractal packetize <input-file|-> --out-dir <dir> [--leaf-size <bytes>]
 *        c-ipfs fractal reconstruct <manifest.json> --slices <dir> --out <output-file|->
 * Returns 1 on success, 0 on failure.
 */
int ipfs_fractal(int argc, char** argv);
