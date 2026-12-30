// The plugin runs in a private V8 context on the renderer or worker thread.
export default {
  // The host supplies the optional WebAssembly instance at startup.
  init(env) {
    this.wasm = env.wasm;
  },

  // Log script metadata and optionally rewrite the source before compilation.
  onBeforeCompileScript(info) {
    // info: { url, origin, frameId, isEval, isModule, isWorker, source }
    if (info.isEval) {
      zebkit.log("v8.eval", { url: info.url, len: info.source.length, preview: info.source.slice(0, 200) });
    }
    if (this.wasm?.exports?.rewrite_js) {
      return this.wasm.exports.rewrite_js(info.url, info.source); // A string replaces the source. Null or undefined keeps it.
    }
  },

  // Log the WebAssembly input size before compilation.
  onBeforeCompileWasm(info) {
    // info: { url, origin, bytes: Uint8Array }
    zebkit.log("v8.wasm", { url: info.url, size: info.bytes.byteLength });
  },

  // Observe WebIDL members and V8 built-ins.
  members: {
    "WebGLRenderingContext.getParameter": {
      before(call) {
        // call: { origin, frameId, targetName, memberName, args, skip(ret) }
        zebkit.log("webgl.getParameter.in", { pname: call.args[0] });
      },
      after(call, result) {
        zebkit.log("webgl.getParameter.out", { pname: call.args[0], result });
        return result; // Return a different value here to replace the result.
      }
    },
    "JSON.parse": {
      after(call, result) {
        zebkit.log("v8.json_parse", { origin: call.origin, len: String(call.args[0]).length });
        return result;
      }
    }
  }
};
