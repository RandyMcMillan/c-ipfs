#pragma once

/**
 * c-ipfs tui — ipfswatch-style live dashboard (#36).
 * Renders identity, bandwidth (with history), peers, repo/DHT stats and
 * pubsub state from the local daemon's HTTP API. q quits.
 */
int ipfs_tui(int argc, char** argv);
