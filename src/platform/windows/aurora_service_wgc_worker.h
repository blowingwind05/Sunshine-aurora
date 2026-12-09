/**
 * @file src/platform/windows/aurora_service_wgc_worker.h
 * @brief Host-side client for ordinary desktop capture in the console user's session.
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>

#include <d3d11.h>

namespace platf {
  enum class capture_e;
}

namespace platf::dxgi {
  class display_base_t;

  /** @brief Own the user-session WGC process and copy its frames onto the host's D3D11 device. */
  class service_wgc_proxy {
  public:
    /** @brief Construct an inactive capture proxy. */
    service_wgc_proxy();
    /** @brief Stop capture and release the worker's IPC resources. */
    ~service_wgc_proxy();

    /**
     * @brief Launch a worker for a monitor on the admitted console desktop.
     * @param display Host display that owns the capture device and immediate context.
     * @param output_desc DXGI description of the monitor to capture.
     * @param format Capture texture format.
     * @param exclude_cursor Whether to permanently disable WGC cursor composition.
     * @return Zero on success, or minus one on error.
     */
    int init(display_base_t *display, const DXGI_OUTPUT_DESC &output_desc, DXGI_FORMAT format, bool exclude_cursor);

    /**
     * @brief Copy the latest worker frame into a host-owned texture.
     * @param timeout Time to wait for publication when no unread frame is available.
     * @param out Receives an owned COM reference on success.
     * @param out_time Receives the original WGC timestamp in 100 ns ticks.
     * @return Status of the frame acquisition attempt.
     */
    capture_e next_frame(std::chrono::milliseconds timeout, ID3D11Texture2D **out, std::uint64_t &out_time);

    /**
     * @brief Set the worker's cursor composition preference when exclusion is disabled.
     * @param visible Whether WGC should include the cursor.
     */
    void set_cursor_visible(bool visible);

    /**
     * @brief Set physical cursor visibility in the worker's desktop when video excludes the cursor.
     * @param hide Whether the privacy curtain wants the cursor hidden.
     */
    void set_hide_physical_cursor(bool hide);

    /** @brief Request shutdown, bound the wait for process exit, and release all resources. */
    void stop();

  private:
    struct state;
    std::unique_ptr<state> worker;  ///< IPC and graphics resources for a running worker.
  };
}  // namespace platf::dxgi
