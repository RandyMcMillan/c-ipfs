export interface CidParts {
  version: number;
  codec: number;
  bytes: Uint8Array;
  digest: Uint8Array;
}

export interface DagPbLink {
  Name: string;
  Hash: string;
  Size: number;
  Version: number;
  Codec: number;
}

export interface UnixFsInfo {
  type: number;
  typeName: string;
  filesize: number;
  dataLength: number;
  blockSizes: number[];
  hashType: number;
  fanout: number;
  mode: number | null;
  mtime: { seconds: number; nanoseconds: number } | null;
}

export interface CarImportResult {
  roots: string[];
  blocks: number;
}

export interface AsmapEntry {
  cidr: string;
  asn: number;
}

export interface CipfsCodec {
  version(): string;
  sha256(data: Uint8Array): Uint8Array;
  multihashSha256(data: Uint8Array): Uint8Array;
  multihashUnwrap(multihash: Uint8Array): Uint8Array;
  varintEncode(value: number | bigint): Uint8Array;
  varintDecode(buf: Uint8Array): { value: bigint; bytesRead: number };
  multibaseEncode(base: string, data: Uint8Array): string;
  multibaseDecode(text: string): Uint8Array;
  cidParse(text: string): CidParts;
  cidBuild(version: number, codec: number, digest: Uint8Array): CidParts & { toString: string };
  cidFromBytes(bytes: Uint8Array): CidParts;
  dagJsonToCbor(json: string | object): Uint8Array;
  cborToDagJson(cbor: Uint8Array): string;
  cborDecode(cbor: Uint8Array): unknown;
  dagPbLinks(block: Uint8Array): DagPbLink[];
  unixfsInspect(block: Uint8Array): UnixFsInfo;
  unixfsFileBytes(block: Uint8Array): Uint8Array;
  openStore(): CipfsStore;
  asmapNew(): CipfsAsmap;
  asmapDecodeRaw(data: Uint8Array): CipfsAsmap;
  fractalPacketize(data: Uint8Array, leafSize?: number): CipfsFractal;
  fractalFromJson(json: string | object): CipfsFractal;
}

export interface FractalSliceEntry {
  id: string;
  /** 0 = leaf, 1 = parity; internal nodes have parity !== ''. */
  kind: 0 | 1;
  offset: number;
  length: number;
  stored_length: number;
  sha256: string;
  left: string;
  right: string;
  parity: string;
}

export interface FractalManifest {
  version: number;
  alg: string;
  total_length: number;
  leaf_size: number;
  root_id: string;
  slices: FractalSliceEntry[];
}

export interface CipfsFractal {
  manifest(): FractalManifest;
  manifestJson(): string;
  getSlice(id: string): Uint8Array | null;
  setSlice(id: string, bytes: Uint8Array): void;
  repair(): Uint8Array;
  free(): void;
}

export interface CipfsStore {
  put(cid: string | Uint8Array, block: Uint8Array): void;
  importCar(car: Uint8Array): CarImportResult;
  cat(cid: string): Uint8Array;
  ls(cid: string): DagPbLink[];
  free(): void;
}

export interface CipfsAsmap {
  insertCidr(cidr: string, asn: number): void;
  removeCidr(cidr: string): boolean;
  lookup(ip: string): number;
  encodeRaw(): Uint8Array;
  static decodeRaw(data: Uint8Array): CipfsAsmap;
  free(): void;
}

export declare function createCipfsCodec(options?: {
  glueUrl?: string | URL;
  wasmUrl?: string | URL;
  wasmMemory?: WebAssembly.Memory;
}): Promise<CipfsCodec>;
