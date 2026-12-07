#pragma once

#include "capture/screencopy_capture.h"
#include "render/animation/animation_manager.h"
#include "render/scene/input_dispatcher.h"
#include "shell/wayland/wayland_toplevels.h"
#include "ui/controls/scroll_view.h"
#include "ui/palette.h"
#include "ui/popup_chrome.h"
#include "ui/popup_parent.h"
#include "ui/signal.h"
#include "ui/surface_shadow.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class Box;
class Button;
class CompositorPlatform;
class Flex;
class Glyph;
class Image;
class InputArea;
class Label;
class Node;
class PopupSurface;
class RectNode;
class RenderContext;
class Renderer;
class ToplevelThumbnailCapture;
class WaylandConnection;
struct PointerEvent;
struct wl_surface;

struct TaskbarWindowPreviewItem {
  std::string key;
  ToplevelInfo info;
  std::string title;
  std::string appLabel;
  std::string iconPath;
  std::shared_ptr<const ToplevelIconPixels> iconPixels;
  std::uintptr_t captureHandle = 0;
  bool active = false;
  bool minimized = false;
};

struct TaskbarWindowPreviewPlacement {
  std::uint32_t anchor = 0;
  std::uint32_t gravity = 0;
  std::int32_t offsetX = 0;
  std::int32_t offsetY = 0;
  popup_chrome::Attachment chromeAttachment{
      .horizontal = popup_chrome::HorizontalAttachment::Center,
      .vertical = popup_chrome::VerticalAttachment::Top,
  };
};

struct TaskbarWindowPreviewRequest {
  std::vector<TaskbarWindowPreviewItem> items;
  std::string barPosition = "top";
  bool vertical = false;
  float contentScale = 1.0F;
  float backgroundOpacity = 1.0F;
  float cardOpacity = 1.0F;
  bool panelShadow = true;
  bool contactShadow = false;
  float maxExtent = 0.0F;
  // Distance along the bar's main axis from the hovered tile center to each visible end of the bar.
  float barMainStartClearance = 0.0F;
  float barMainEndClearance = 0.0F;
  PopupAnchorRect anchor;
  PopupSurfaceParent parent;
  TaskbarWindowPreviewPlacement placement;
  wl_surface* parentSurface = nullptr;
};

// Non-grabbing hover popup showing live window thumbnails for a taskbar tile.
// Arranges preview cards horizontally on horizontal bars and vertically on vertical bars.
class TaskbarWindowPreviewPopup {
public:
  TaskbarWindowPreviewPopup(WaylandConnection& wayland, RenderContext& renderContext, CompositorPlatform& platform);
  ~TaskbarWindowPreviewPopup();

  void open(TaskbarWindowPreviewRequest request);
  void updateItems(std::vector<TaskbarWindowPreviewItem> items);
  void close();
  void closeAnimated();
  bool isOpen() const noexcept;
  bool isClosing() const noexcept { return m_closing; }
  bool pointerInside() const noexcept { return m_pointerInside; }
  wl_surface* wlSurface() const noexcept { return m_wlSurface; }

  void setOnActivate(std::function<void(const ToplevelInfo&)> callback);
  void setOnClose(std::function<void(const ToplevelInfo&)> callback);
  void setOnPointerEnter(std::function<void()> callback);
  void setOnPointerLeave(std::function<void()> callback);
  void setOnDismissed(std::function<void()> callback);
  void setShadowConfig(const ShadowStyle& shadow);
  void setAppIconColorizeTint(std::optional<ColorSpec> tint);

  bool onPointerEvent(const PointerEvent& event);

private:
  struct CardEntry {
    TaskbarWindowPreviewItem item;
    std::shared_ptr<const ScreencopyImage> thumbnail;
    InputArea* cardArea = nullptr;
    Box* cardBox = nullptr;
    Image* thumbnailImage = nullptr;
    Image* iconImage = nullptr;
    Glyph* fallbackGlyph = nullptr;
    Box* minimizeIndicator = nullptr;
    Label* titleLabel = nullptr;
    Button* closeButton = nullptr;
    bool hovered = false;
    bool thumbnailUploaded = false;
  };

  struct ThumbnailRequest {
    std::string key;
    std::uintptr_t captureHandle = 0;
    int width = 0;
    int height = 0;
  };

  void rebuildScene();
  void applyReveal(float progress);
  void startOpenAnimation();
  void applyCardVisualState(CardEntry& card);
  void enqueueMissingThumbnails();
  void captureNextThumbnail();
  void cancelThumbnailCaptures();
  void uploadThumbnails(Renderer& renderer);
  void requestRedraw();
  void releaseAttachedPopup();

  WaylandConnection& m_wayland;
  RenderContext& m_renderContext;
  CompositorPlatform& m_platform;

  std::unique_ptr<PopupSurface> m_surface;
  std::unique_ptr<Node> m_sceneRoot;
  Node* m_revealClipNode = nullptr;
  Node* m_revealContentNode = nullptr;
  RectNode* m_panelShadowNode = nullptr;
  Box* m_bgNode = nullptr;
  RectNode* m_panelContactShadowNode = nullptr;
  AnimationManager m_animations;
  AnimationManager::Id m_revealAnimId = 0;
  float m_revealProgress = 0.0F;
  bool m_openAnimationPending = false;
  bool m_closing = false;

  InputDispatcher m_inputDispatcher;
  ScrollViewState m_scrollState{};
  ScrollView* m_scrollView = nullptr;
  Flex* m_cardsContainer = nullptr;
  wl_surface* m_wlSurface = nullptr;
  wl_surface* m_parentSurface = nullptr;
  bool m_pointerInside = false;
  std::string m_barPosition = "top";
  bool m_vertical = false;
  float m_contentScale = 1.0F;
  float m_backgroundOpacity = 1.0F;
  float m_cardOpacity = 1.0F;
  bool m_panelShadow = true;
  bool m_contactShadow = false;
  float m_maxExtent = 0.0F;
  float m_barMainStartClearance = 0.0F;
  float m_barMainEndClearance = 0.0F;
  bool m_concaveStart = false;
  bool m_concaveEnd = false;
  popup_chrome::Geometry m_chrome{};
  ShadowStyle m_shadowConfig;
  std::optional<ColorSpec> m_appIconColorizeTint;

  std::vector<CardEntry> m_cards;
  std::unique_ptr<ToplevelThumbnailCapture> m_thumbnailCapture;
  std::deque<ThumbnailRequest> m_thumbnailQueue;
  std::string m_inFlightThumbnailKey;

  std::function<void(const ToplevelInfo&)> m_onActivate;
  std::function<void(const ToplevelInfo&)> m_onClose;
  std::function<void()> m_onPointerEnter;
  std::function<void()> m_onPointerLeave;
  std::function<void()> m_onDismissed;

  Signal<>::ScopedConnection m_paletteConn;
  std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};
