// Compiled with js_native_api_v8.cc. Only Rutis-owned N-API references
// may enter here. No napi_ref is converted to a V8 handle by the host.
extern "C" int rutis_v8_step_v4(const char*, uint8_t*, size_t, uint64_t*, int*, size_t);

extern "C" __declspec(dllexport) int rutis_node_step_v3(
    napi_env env, napi_ref const* refs, size_t roots, size_t count,
    uint8_t* live, uint64_t* epoch, int* pretrace) {
  if (!env || env->isolate != v8::Isolate::TryGetCurrent()) return -1;
  if (!count) return rutis_v8_step_v4(nullptr, nullptr, 0, epoch, nullptr, 0);
  if (!refs || !live || !roots || roots >= count || count == SIZE_MAX) return -1;
  // Labels live through all collections triggered by this call. Root N-API
  // references stay strong throughout. Temporarily pin the weak watch tokens
  // so they too can be sampled without running any of their finalizers.
  std::vector<char> tags(count + 1, 0);
  size_t enrolled = 0;
  auto at = [&](size_t i) {
    return reinterpret_cast<v8impl::Reference*>(refs[i]);
  };
  for (; enrolled < count; ++enrolled) {
    auto* ref = at(enrolled);
    if (!ref || ref->refcount() != (enrolled < roots ? 1u : 0u)) break;
    if (enrolled >= roots && !ref->Ref()) break;
    ref->RutisLabel(tags.data() + enrolled);
  }
  int ok = enrolled == count ? rutis_v8_step_v4(tags.data(), live, count, epoch, pretrace, roots) : -1;
  while (enrolled) {
    auto* ref = at(--enrolled);
    ref->RutisLabel(nullptr);
    if (enrolled >= roots) ref->Unref();
  }
  return ok;
}

extern "C" __declspec(dllexport) int rutis_node_step_v2(
    napi_env env, napi_ref const* refs, size_t roots, size_t count,
    uint8_t* live, uint64_t* epoch) {
  return rutis_node_step_v3(env, refs, roots, count, live, epoch, nullptr);
}

extern "C" int rutis_v8_dense_v2(v8::Local<v8::Value>, int32_t*);
extern "C" __declspec(dllexport) int rutis_node_dense_v2(
    napi_env env, napi_value value, int32_t* out) {
  if (!env || !value || !out || env->isolate != v8::Isolate::TryGetCurrent()) return -1;
  return rutis_v8_dense_v2(v8impl::V8LocalValueFromJsValue(value), out);
}
