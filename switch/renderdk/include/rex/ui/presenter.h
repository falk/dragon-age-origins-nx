#pragma once
// DAO: what RenderDk needs of the SDK's presenter (rexglue-sdk-nx's rex/ui/presenter.h, whose
// mailboxes, UI drawers and surfaces DAO doesn't use): RefreshGuestOutput with its context. The
// names and signatures are the SDK's, so RenderDk's code is unchanged. The implementation is
// switch/renderdk/dao/presenter_dao.cpp.
#include <cstdint>
#include <functional>

namespace rex::ui {

class Presenter {
 public:
  class GuestOutputRefreshContext {
   public:
    GuestOutputRefreshContext(const GuestOutputRefreshContext&) = delete;
    GuestOutputRefreshContext& operator=(const GuestOutputRefreshContext&) = delete;
    virtual ~GuestOutputRefreshContext() = default;
    void SetIs8bpc(bool is_8bpc) { is_8bpc_out_ref_ = is_8bpc; }

   protected:
    explicit GuestOutputRefreshContext(bool& is_8bpc_out_ref) : is_8bpc_out_ref_(is_8bpc_out_ref) {
      is_8bpc_out_ref = false;
    }

   private:
    bool& is_8bpc_out_ref_;
  };

  virtual ~Presenter() = default;

  // The refresher draws the guest's frame into the context's image and submits before returning;
  // the presenter shows it. false if nothing was shown.
  virtual bool RefreshGuestOutput(uint32_t frontbuffer_width, uint32_t frontbuffer_height,
                                  uint32_t display_aspect_ratio_x, uint32_t display_aspect_ratio_y,
                                  std::function<bool(GuestOutputRefreshContext& context)> refresher) = 0;
};

}  // namespace rex::ui
