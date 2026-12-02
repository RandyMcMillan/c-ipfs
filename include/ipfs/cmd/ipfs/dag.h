#pragma once

/**
 * CAR v1 import/export (kubo-compatible shapes).
 * Usage: ipfs dag import <file.car>|-   — import a CAR v1 stream
 *        ipfs dag export <cid>          — write the DAG as CAR v1 to stdout
 * Returns 1 on success, 0 on failure.
 */
int ipfs_dag(int argc, char** argv);
