// SPDX-License-Identifier: Apache-2.0
// The guest receives only pointers to our own records and well-typed interface
// tables. No device, service or playback is involved.
template <class Interface>
struct D12Interface {
  using Table = std::remove_cv_t<std::remove_pointer_t<std::remove_cv_t<std::remove_pointer_t<Interface>>>>;
  Table table{};
  const Table* ptr = &table;
  Interface self() { return &ptr; }
};
template <size_t Cookie, uint16_t Identity, typename F> struct D12Callback;
template <size_t Cookie, uint16_t Identity, typename R, typename... A>
struct D12Callback<Cookie, Identity, R(*)(A...)> {
  static GuestAddr Recorder() {
    return MakeOrdinaryRecorder<Cookie, R, A...>(Identity);
  }
  template <typename S>
  static void Fire(R(*cb)(A...), S self, CallbackWords& e, CallbackWords& a) {
    auto args = GetOrdinaryArgs<Cookie,A...>(0,std::index_sequence_for<A...>{});
    std::get<0>(args) = self;
    std::apply([&](auto... x){ (e.push_back(CallbackArgumentWord(x)),...); },args);
    e.resize(8,0);
    e.push_back(1);
    if constexpr (std::is_void_v<R>) e.push_back(0);
    else e.push_back(CallbackWord(CallbackResult<R>(0)));
    e.push_back(Identity);
    if constexpr (std::is_void_v<R>) std::apply(cb,args);
    else cb_returns[0] = CallbackWord(std::apply(cb,args));
    AppendActualCallback(a,0);
  }
  static bool NewRecord() { return NewCallbackRecord<R>(0) != nullptr; }
};
template <size_t Cookie, uint16_t Identity, typename F> struct D12Reg;
template <size_t Cookie, uint16_t Identity, typename R, typename S, typename C, typename P>
struct D12Reg<Cookie, Identity, R (*)(S,C,P)> {
  using CB = D12Callback<Cookie,Identity,C>;
  static inline S self{};
  static inline C expected_cb{};
  static inline bool want_null{};
  static inline CallbackWords ex,got;
  static inline unsigned hits{};
  static R Invoke(S s,C cb,P p) {
    ++hits;
    EXPECT_EQ(s,self);
    EXPECT_EQ(static_cast<const void*>(p),static_cast<const void*>(cb_records[0]));
    EXPECT_EQ(cb,expected_cb);
    if (s!=self || cb!=expected_cb || static_cast<const void*>(p)!=cb_records[0]) return R(13);
    if (want_null) { EXPECT_EQ(cb,nullptr); return R(0); }
    if (!cb) { ADD_FAILURE(); return R(13); }
    CB::Fire(cb,self,ex,got);
    return R(0);
  }
};
