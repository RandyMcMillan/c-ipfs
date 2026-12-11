async function loadGlue(glueUrl, wasmUrl) {
  if (glueUrl) {
    const m = await import(String(glueUrl));
    return {
      create: m.default,
      wasmUrl: wasmUrl ? String(wasmUrl) : new URL('./cipfs-codec.wasm', String(glueUrl)).href,
    };
  }
  try {
    const m = await import('./build/cipfs-codec-glue.mjs');
    return { create: m.default, wasmUrl: new URL('./build/cipfs-codec.wasm', import.meta.url).href };
  } catch {
    const m = await import('./cipfs-codec-glue.mjs');
    return { create: m.default, wasmUrl: new URL('./cipfs-codec.wasm', import.meta.url).href };
  }
}

const textEncoder = new TextEncoder();
const textDecoder = new TextDecoder();

function fail(what) {
  throw new Error(`c-ipfs codec: ${what} failed`);
}

function alloc(mod, n) {
  const ptr = mod._cipfs_wasm_alloc(n > 0 ? n : 1);
  if (!ptr) throw new Error('c-ipfs codec: out of memory');
  // ALLOW_MEMORY_GROWTH detaches the old buffer when the heap grows; refresh
  // the cached views after every allocation.
  mod.u8 = new Uint8Array(mod.memory.buffer);
  mod.u32 = new Uint32Array(mod.memory.buffer);
  mod.i32 = new Int32Array(mod.memory.buffer);
  return ptr;
}

function writeBytes(mod, bytes) {
  const len = bytes.byteLength;
  const ptr = alloc(mod, len);
  if (len > 0) mod.u8.set(bytes, ptr);
  return { ptr, len };
}

function writeString(mod, str) {
  const bytes = typeof str === 'string' ? textEncoder.encode(str) : str;
  const len = bytes.byteLength;
  const ptr = alloc(mod, len + 1);
  if (len > 0) mod.u8.set(bytes, ptr);
  mod.u8[ptr + len] = 0;
  return { ptr, len };
}

function callOut(mod, what, fn) {
  const slots = alloc(mod, 8);
  mod.u32[slots >>> 2] = 0;
  mod.u32[(slots + 4) >>> 2] = 0;
  try {
    const rc = fn(slots, slots + 4);
    if (rc !== 1) fail(what);
    const ptr = mod.u32[slots >>> 2];
    const len = mod.u32[(slots + 4) >>> 2];
    try {
      return mod.u8.slice(ptr, ptr + len);
    } finally {
      if (ptr) mod._cipfs_wasm_free(ptr);
    }
  } finally {
    mod._cipfs_wasm_free(slots);
  }
}

function callOutString(mod, what, fn) {
  return textDecoder.decode(callOut(mod, what, fn));
}

function fixedOut(mod, what, size, fn, useReturnLength = false) {
  const ptr = alloc(mod, size);
  try {
    const n = fn(ptr, size);
    if (n <= 0) fail(what);
    return mod.u8.slice(ptr, ptr + (useReturnLength ? n : size));
  } finally {
    mod._cipfs_wasm_free(ptr);
  }
}

export async function createCipfsCodec(options = {}) {
  const memory = options.wasmMemory ?? new WebAssembly.Memory({ initial: 256, maximum: 32768 });
  const { create, wasmUrl } = await loadGlue(options.glueUrl, options.wasmUrl);
  const mod = await create({
    ...options,
    wasmMemory: memory,
    locateFile: (path, prefix) => {
      if (path.endsWith('.wasm')) return options.wasmUrl ? String(options.wasmUrl) : wasmUrl;
      return prefix + path;
    },
  });
  mod.memory = memory;

  function wrapAsmap(handle) {
    return {
      insertCidr(cidr, asn) {
        const { ptr } = writeString(mod, cidr);
        try {
          if (mod._cipfs_asmap_insert_cidr(handle, ptr, asn >>> 0) !== 1) fail(`asmap.insertCidr(${cidr})`);
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      },
      removeCidr(cidr) {
        const { ptr } = writeString(mod, cidr);
        try {
          return mod._cipfs_asmap_remove_cidr(handle, ptr) === 1;
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      },
      lookup(ip) {
        const { ptr } = writeString(mod, ip);
        try {
          return mod._cipfs_asmap_lookup(handle, ptr) >>> 0;
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      },
      encodeRaw() {
        return callOut(mod, 'asmap.encodeRaw', (outSlot, lenSlot) => mod._cipfs_asmap_encode_raw(handle, outSlot, lenSlot));
      },
      free() {
        mod._cipfs_asmap_free(handle);
      },
    };
  }

  function wrapFractal(handle) {
    let freed = false;
    const check = () => {
      if (freed) throw new Error('c-ipfs codec: fractal handle already freed');
    };
    return {
      manifest() {
        check();
        return JSON.parse(callOutString(mod, 'fractal.manifest', (outSlot, lenSlot) =>
          mod._cipfs_fractal_to_json(handle, outSlot, lenSlot)));
      },
      manifestJson() {
        check();
        return callOutString(mod, 'fractal.manifestJson', (outSlot, lenSlot) =>
          mod._cipfs_fractal_to_json(handle, outSlot, lenSlot));
      },
      getSlice(id) {
        check();
        const { ptr } = writeString(mod, id);
        try {
          const slots = alloc(mod, 8);
          mod.u32[slots >>> 2] = 0;
          mod.u32[(slots + 4) >>> 2] = 0;
          try {
            const rc = mod._cipfs_fractal_get_slice(handle, ptr, slots, slots + 4);
            if (rc !== 1) return null;
            const outPtr = mod.u32[slots >>> 2];
            const outLen = mod.u32[(slots + 4) >>> 2];
            try {
              return mod.u8.slice(outPtr, outPtr + outLen);
            } finally {
              if (outPtr) mod._cipfs_wasm_free(outPtr);
            }
          } finally {
            mod._cipfs_wasm_free(slots);
          }
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      },
      setSlice(id, bytes) {
        check();
        const s = writeString(mod, id);
        const b = writeBytes(mod, bytes);
        try {
          if (mod._cipfs_fractal_set_slice(handle, s.ptr, b.ptr, b.len) !== 1) fail(`fractal.setSlice(${id})`);
        } finally {
          mod._cipfs_wasm_free(s.ptr);
          mod._cipfs_wasm_free(b.ptr);
        }
      },
      repair() {
        check();
        return callOut(mod, 'fractal.repair', (outSlot, lenSlot) =>
          mod._cipfs_fractal_repair_bytes(handle, outSlot, lenSlot));
      },
      free() {
        if (!freed) {
          freed = true;
          mod._cipfs_fractal_free(handle);
        }
      },
    };
  }

  const api = {
    version() {
      return mod.UTF8ToString(mod._cipfs_wasm_version());
    },

    sha256(data) {
      return fixedOut(mod, 'sha256', 32, (out) => {
        const { ptr, len } = writeBytes(mod, data);
        try {
          return mod._cipfs_sha256(ptr, len, out);
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      });
    },

    multihashSha256(data) {
      return fixedOut(mod, 'multihashSha256', 34, (out) => {
        const { ptr, len } = writeBytes(mod, data);
        try {
          return mod._cipfs_multihash_sha256(ptr, len, out);
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      });
    },

    multihashUnwrap(mh) {
      return callOut(mod, 'multihashUnwrap', (outSlot, lenSlot) => {
        const { ptr, len } = writeBytes(mod, mh);
        try {
          return mod._cipfs_multihash_unwrap(ptr, len, outSlot, lenSlot);
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      });
    },

    varintEncode(value) {
      return fixedOut(mod, 'varintEncode', 10, (out) => mod._cipfs_varint_encode(BigInt(value), out, 10), true);
    },

    varintDecode(buf) {
      const { ptr, len } = writeBytes(mod, buf);
      const valSlot = alloc(mod, 8);
      const usedSlot = alloc(mod, 4);
      try {
        if (mod._cipfs_varint_decode(ptr, len, valSlot, usedSlot) !== 1) fail('varintDecode');
        const lo = BigInt(mod.u32[valSlot >>> 2]);
        const hi = BigInt(mod.u32[(valSlot + 4) >>> 2]);
        return { value: (hi << 32n) | lo, bytesRead: mod.u32[usedSlot >>> 2] };
      } finally {
        mod._cipfs_wasm_free(ptr);
        mod._cipfs_wasm_free(valSlot);
        mod._cipfs_wasm_free(usedSlot);
      }
    },

    multibaseEncode(base, data) {
      const code = typeof base === 'string' ? base.charCodeAt(0) : base;
      const cap = data.byteLength * 3 + 16;
      const bytes = fixedOut(mod, 'multibaseEncode', cap, (out) => {
        const { ptr, len } = writeBytes(mod, data);
        try {
          return mod._cipfs_multibase_encode(code, ptr, len, out, cap);
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      }, true);
      return textDecoder.decode(bytes);
    },

    multibaseDecode(text) {
      return callOut(mod, 'multibaseDecode', (outSlot, lenSlot) => {
        const { ptr, len } = writeString(mod, text);
        try {
          return mod._cipfs_multibase_decode(ptr, len, outSlot, lenSlot);
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      });
    },

    cidParse(text) {
      const slots = alloc(mod, 16);
      const { ptr, len } = writeString(mod, text);
      try {
        if (mod._cipfs_cid_parse(ptr, len, slots, slots + 4, slots + 8, slots + 12) !== 1) fail(`cidParse(${text})`);
        const bytes = mod.u8.slice(mod.u32[slots >>> 2], mod.u32[slots >>> 2] + mod.u32[(slots + 4) >>> 2]);
        mod._cipfs_wasm_free(mod.u32[slots >>> 2]);
        return {
          version: mod.i32[(slots + 8) >> 2],
          codec: mod.i32[(slots + 12) >> 2],
          bytes,
          digest: api.cidFromBytes(bytes).digest,
        };
      } finally {
        mod._cipfs_wasm_free(ptr);
        mod._cipfs_wasm_free(slots);
      }
    },

    cidBuild(version, codec, digest) {
      const slots = alloc(mod, 16);
      const { ptr, len } = writeBytes(mod, digest);
      try {
        if (mod._cipfs_cid_build(version, codec, ptr, len, slots, slots + 4, slots + 8, slots + 12) !== 1) fail('cidBuild');
        const bytes = mod.u8.slice(mod.u32[slots >>> 2], mod.u32[slots >>> 2] + mod.u32[(slots + 4) >>> 2]);
        const strPtr = mod.u32[(slots + 8) >>> 2];
        const strLen = mod.u32[(slots + 12) >>> 2];
        const toString = textDecoder.decode(mod.u8.subarray(strPtr, strPtr + strLen));
        mod._cipfs_wasm_free(mod.u32[slots >>> 2]);
        mod._cipfs_wasm_free(strPtr);
        return { version, codec, digest: digest.slice(), bytes, toString };
      } finally {
        mod._cipfs_wasm_free(ptr);
        mod._cipfs_wasm_free(slots);
      }
    },

    cidFromBytes(bytes) {
      const { ptr, len } = writeBytes(mod, bytes);
      const meta = alloc(mod, 8);
      try {
        if (mod._cipfs_cid_parts(ptr, len, meta, meta + 4) !== 1) fail('cidFromBytes');
        const version = mod.i32[meta >> 2];
        const codec = mod.i32[(meta + 4) >> 2];
        const digest = callOut(mod, 'cidFromBytes', (outSlot, lenSlot) => mod._cipfs_cid_digest_bytes(ptr, len, outSlot, lenSlot));
        return { version, codec, bytes: bytes.slice(), digest };
      } finally {
        mod._cipfs_wasm_free(ptr);
        mod._cipfs_wasm_free(meta);
      }
    },

    dagJsonToCbor(json) {
      const text = typeof json === 'string' ? json : JSON.stringify(json);
      return callOut(mod, 'dagJsonToCbor', (outSlot, lenSlot) => {
        const { ptr, len } = writeString(mod, text);
        try {
          return mod._cipfs_dag_json_to_cbor(ptr, len, outSlot, lenSlot);
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      });
    },

    cborToDagJson(cbor) {
      return callOutString(mod, 'cborToDagJson', (outSlot, lenSlot) => {
        const { ptr, len } = writeBytes(mod, cbor);
        try {
          return mod._cipfs_cbor_to_dag_json(ptr, len, outSlot, lenSlot);
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      });
    },

    cborDecode(cbor) {
      return JSON.parse(api.cborToDagJson(cbor));
    },

    dagPbLinks(block) {
      return JSON.parse(callOutString(mod, 'dagPbLinks', (outSlot, lenSlot) => {
        const { ptr, len } = writeBytes(mod, block);
        try {
          return mod._cipfs_dag_pb_links_json(ptr, len, outSlot, lenSlot);
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      }));
    },

    unixfsInspect(block) {
      return JSON.parse(callOutString(mod, 'unixfsInspect', (outSlot, lenSlot) => {
        const { ptr, len } = writeBytes(mod, block);
        try {
          return mod._cipfs_unixfs_inspect_json(ptr, len, outSlot, lenSlot);
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      }));
    },

    unixfsFileBytes(block) {
      return callOut(mod, 'unixfsFileBytes', (outSlot, lenSlot) => {
        const { ptr, len } = writeBytes(mod, block);
        try {
          return mod._cipfs_unixfs_file_bytes(ptr, len, outSlot, lenSlot);
        } finally {
          mod._cipfs_wasm_free(ptr);
        }
      });
    },

    openStore() {
      const handle = mod._cipfs_store_new();
      if (!handle) throw new Error('c-ipfs codec: out of memory');
      return {
        put(cid, block) {
          const c = writeString(mod, typeof cid === 'string' ? cid : '');
          const b = writeBytes(mod, block);
          const cb = typeof cid === 'string' ? { ptr: 0, len: 0 } : writeBytes(mod, cid);
          try {
            if (mod._cipfs_store_put(handle, c.ptr, cb.ptr, cb.len, b.ptr, b.len) !== 1) fail('store.put');
          } finally {
            mod._cipfs_wasm_free(c.ptr);
            if (cb.ptr) mod._cipfs_wasm_free(cb.ptr);
            mod._cipfs_wasm_free(b.ptr);
          }
        },
        importCar(car) {
          return JSON.parse(callOutString(mod, 'store.importCar', (outSlot, lenSlot) => {
            const { ptr, len } = writeBytes(mod, car);
            try {
              return mod._cipfs_car_import_mem(handle, ptr, len, outSlot, lenSlot);
            } finally {
              mod._cipfs_wasm_free(ptr);
            }
          }));
        },
        cat(cid) {
          return callOut(mod, `store.cat(${cid})`, (outSlot, lenSlot) => {
            const { ptr } = writeString(mod, cid);
            try {
              return mod._cipfs_store_cat(handle, ptr, outSlot, lenSlot);
            } finally {
              mod._cipfs_wasm_free(ptr);
            }
          });
        },
        ls(cid) {
          return JSON.parse(callOutString(mod, `store.ls(${cid})`, (outSlot, lenSlot) => {
            const { ptr } = writeString(mod, cid);
            try {
              return mod._cipfs_store_ls_json(handle, ptr, outSlot, lenSlot);
            } finally {
              mod._cipfs_wasm_free(ptr);
            }
          }));
        },
        free() {
          mod._cipfs_store_free(handle);
        },
      };
    },

    asmapNew() {
      const handle = mod._cipfs_asmap_new();
      if (!handle) throw new Error('c-ipfs codec: out of memory');
      return wrapAsmap(handle);
    },

    asmapDecodeRaw(data) {
      const { ptr, len } = writeBytes(mod, data);
      try {
        const handle = mod._cipfs_asmap_decode_raw(ptr, len);
        if (!handle) fail('asmapDecodeRaw');
        return wrapAsmap(handle);
      } finally {
        mod._cipfs_wasm_free(ptr);
      }
    },

    fractalPacketize(data, leafSize = 65536) {
      const { ptr, len } = writeBytes(mod, data);
      try {
        const handle = mod._cipfs_fractal_packetize(ptr, len, leafSize >>> 0);
        if (!handle) fail('fractalPacketize');
        return wrapFractal(handle);
      } finally {
        mod._cipfs_wasm_free(ptr);
      }
    },

    fractalFromJson(json) {
      const { ptr } = writeString(mod, typeof json === 'string' ? json : JSON.stringify(json));
      try {
        const handle = mod._cipfs_fractal_from_json(ptr);
        if (!handle) fail('fractalFromJson');
        return wrapFractal(handle);
      } finally {
        mod._cipfs_wasm_free(ptr);
      }
    },
  };

  return api;
}

export default createCipfsCodec;
