#include "shell/bar/widgets/taskbar_window_preview_popup.h"

#include "capture/toplevel_thumbnail_capture.h"
#include "compositors/compositor_platform.h"
#include "core/deferred_call.h"
#include "core/log.h"
#include "core/ui_phase.h"
#include "cursor-shape-v1-client-protocol.h"
#include "render/core/color.h"
#include "render/core/renderer.h"
#include "render/core/texture_manager.h"
#include "render/render_context.h"
#include "render/scene/input_area.h"
#include "render/scene/node.h"
#include "render/scene/rect_node.h"
#include "shell/panel/attached_panel_context.h"
#include "shell/wayland/foreign_toplevels.h"
#include "ui/builders.h"
#include "ui/controls/button.h"
#include "ui/controls/flex.h"
#include "ui/controls/image.h"
#include "ui/palette.h"
#include "ui/style.h"
#include "wayland/popup_surface.h"
#include "wayland/wayland_connection.h"
#include "wayland/wayland_seat.h"
#include "xdg-shell-client-protocol.h"

#include <algorithm>
#include <cmath>
#include <linux/input-event-codes.h>

namespace {

  const Logger kLog("bar.taskbar_preview");

  constexpr float kCardWidthBase = 220.0F;
  constexpr float kHeaderHeightBase = 24.0F;
  constexpr float kHeaderIconSizeBase = 16.0F;
  constexpr float kFallbackIconSizeBase = 36.0F;
  constexpr float kCloseButtonSizeBase = 20.0F;
  constexpr float kContactShadowBaseThickness = 16.0F;
  constexpr int kMinThumbnailWidth = 240;
  constexpr int kMaxThumbnailWidth = 1024;
  constexpr std::int32_t kShadowSafetyPadding = 2;

  struct PreviewMetrics {
    float outerPad = 0.0F;
    float cardGap = 0.0F;
    float cardPad = 0.0F;
    float headerHeight = 0.0F;
    float headerGap = 0.0F;
    float cardWidth = 0.0F;
    float previewWidth = 0.0F;
    float previewHeight = 0.0F;
    float cardHeight = 0.0F;
    float contentWidth = 1.0F;
    float contentHeight = 1.0F;
  };

  PreviewMetrics computeMetrics(std::size_t count, bool vertical, float scale, float maxExtent) {
    PreviewMetrics m;
    m.outerPad = std::round(Style::spaceMd * scale);
    m.cardGap = std::round(Style::spaceSm * scale);
    m.cardPad = std::round(Style::spaceXs * scale);
    m.headerHeight = std::round(kHeaderHeightBase * scale);
    m.headerGap = std::round(Style::spaceXs * scale);
    m.cardWidth = std::round(kCardWidthBase * scale);
    m.previewWidth = std::max(1.0F, m.cardWidth - (m.cardPad * 2.0F));
    m.previewHeight = std::round(m.previewWidth * 9.0F / 16.0F);
    m.cardHeight = (m.cardPad * 2.0F) + m.headerHeight + m.headerGap + m.previewHeight;

    const float n = static_cast<float>(std::max<std::size_t>(1, count));
    const float gaps = static_cast<float>(count > 1 ? count - 1 : 0) * m.cardGap;
    if (vertical) {
      m.contentWidth = (m.outerPad * 2.0F) + m.cardWidth;
      const float totalH = (m.outerPad * 2.0F) + (n * m.cardHeight) + gaps;
      m.contentHeight = maxExtent > 0.0F ? std::min(totalH, maxExtent) : totalH;
    } else {
      const float totalW = (m.outerPad * 2.0F) + (n * m.cardWidth) + gaps;
      m.contentWidth = maxExtent > 0.0F ? std::min(totalW, maxExtent) : totalW;
      m.contentHeight = (m.outerPad * 2.0F) + m.cardHeight;
    }
    return m;
  }

  CornerShapes previewCornerShapes(std::string_view barPosition, bool concaveStart, bool concaveEnd) noexcept {
    const CornerShape startShape = concaveStart ? CornerShape::Concave : CornerShape::Convex;
    const CornerShape endShape = concaveEnd ? CornerShape::Concave : CornerShape::Convex;
    if (barPosition == "bottom") {
      return CornerShapes{
          .tl = CornerShape::Convex,
          .tr = CornerShape::Convex,
          .br = endShape,
          .bl = startShape,
      };
    }
    if (barPosition == "left") {
      return CornerShapes{
          .tl = startShape,
          .tr = CornerShape::Convex,
          .br = CornerShape::Convex,
          .bl = endShape,
      };
    }
    if (barPosition == "right") {
      return CornerShapes{
          .tl = CornerShape::Convex,
          .tr = startShape,
          .br = endShape,
          .bl = CornerShape::Convex,
      };
    }
    // top (default)
    return CornerShapes{
        .tl = startShape,
        .tr = endShape,
        .br = CornerShape::Convex,
        .bl = CornerShape::Convex,
    };
  }

  RectInsets
  previewLogicalInset(std::string_view barPosition, float radius, bool concaveStart, bool concaveEnd) noexcept {
    const float startInset = concaveStart ? radius : 0.0F;
    const float endInset = concaveEnd ? radius : 0.0F;
    const bool vertical = (barPosition == "left" || barPosition == "right");
    if (vertical) {
      return RectInsets{
          .left = 0.0F,
          .top = startInset,
          .right = 0.0F,
          .bottom = endInset,
      };
    }
    return RectInsets{
        .left = startInset,
        .top = 0.0F,
        .right = endInset,
        .bottom = 0.0F,
    };
  }

  popup_chrome::Geometry computeAttachedChrome(
      float contentWidth, float contentHeight, std::string_view barPosition, float attachedRadius, bool concaveStart,
      bool concaveEnd, const ShadowStyle& shadow, bool shadowEnabled
  ) noexcept {
    popup_chrome::Geometry geometry{
        .contentWidth = std::max(1.0F, contentWidth),
        .contentHeight = std::max(1.0F, contentHeight),
    };

    surface_shadow::Bleed bleed{};
    if (shadowEnabled && surface_shadow::enabled(true, shadow)) {
      bleed = surface_shadow::bleed(true, shadow);
      bleed.left += kShadowSafetyPadding;
      bleed.right += kShadowSafetyPadding;
      bleed.up += kShadowSafetyPadding;
      bleed.down += kShadowSafetyPadding;
    }

    const auto radiusBleed = static_cast<std::int32_t>(std::ceil(attachedRadius));
    const bool verticalBar = (barPosition == "left" || barPosition == "right");
    if (verticalBar) {
      if (concaveStart) {
        bleed.up = std::max(bleed.up, radiusBleed);
      }
      if (concaveEnd) {
        bleed.down = std::max(bleed.down, radiusBleed);
      }
      if (barPosition == "left") {
        bleed.left = 0;
      } else {
        bleed.right = 0;
      }
    } else {
      if (concaveStart) {
        bleed.left = std::max(bleed.left, radiusBleed);
      }
      if (concaveEnd) {
        bleed.right = std::max(bleed.right, radiusBleed);
      }
      if (barPosition == "bottom") {
        bleed.down = 0;
      } else {
        bleed.up = 0;
      }
    }

    geometry.bleed = bleed;
    geometry.surfaceWidth = static_cast<std::uint32_t>(std::max(1.0F, std::ceil(geometry.contentWidth)))
        + static_cast<std::uint32_t>(std::max(0, bleed.left + bleed.right));
    geometry.surfaceHeight = static_cast<std::uint32_t>(std::max(1.0F, std::ceil(geometry.contentHeight)))
        + static_cast<std::uint32_t>(std::max(0, bleed.up + bleed.down));
    return geometry;
  }

} // namespace

TaskbarWindowPreviewPopup::TaskbarWindowPreviewPopup(
    WaylandConnection& wayland, RenderContext& renderContext, CompositorPlatform& platform
)
    : m_wayland(wayland), m_renderContext(renderContext), m_platform(platform),
      m_thumbnailCapture(std::make_unique<ToplevelThumbnailCapture>(wayland)) {}

TaskbarWindowPreviewPopup::~TaskbarWindowPreviewPopup() {
  *m_alive = false;
  close();
}

void TaskbarWindowPreviewPopup::setOnActivate(std::function<void(const ToplevelInfo&)> callback) {
  m_onActivate = std::move(callback);
}

void TaskbarWindowPreviewPopup::setOnClose(std::function<void(const ToplevelInfo&)> callback) {
  m_onClose = std::move(callback);
}

void TaskbarWindowPreviewPopup::setOnPointerEnter(std::function<void()> callback) {
  m_onPointerEnter = std::move(callback);
}

void TaskbarWindowPreviewPopup::setOnPointerLeave(std::function<void()> callback) {
  m_onPointerLeave = std::move(callback);
}

void TaskbarWindowPreviewPopup::setOnDismissed(std::function<void()> callback) { m_onDismissed = std::move(callback); }

void TaskbarWindowPreviewPopup::setShadowConfig(const ShadowStyle& shadow) { m_shadowConfig = shadow; }

void TaskbarWindowPreviewPopup::setAppIconColorizeTint(std::optional<ColorSpec> tint) { m_appIconColorizeTint = tint; }

bool TaskbarWindowPreviewPopup::isOpen() const noexcept { return m_surface != nullptr; }

void TaskbarWindowPreviewPopup::open(TaskbarWindowPreviewRequest request) {
  const bool wasOpenAndVisible = isOpen() && !m_closing;
  auto savedDismissed = std::move(m_onDismissed);
  close();
  m_onDismissed = std::move(savedDismissed);

  if (request.items.empty()) {
    return;
  }

  m_barPosition = std::move(request.barPosition);
  m_vertical = request.vertical;
  m_contentScale = std::max(0.5F, request.contentScale);
  m_backgroundOpacity = std::clamp(request.backgroundOpacity, 0.0F, 1.0F);
  m_cardOpacity = std::clamp(request.cardOpacity, 0.0F, 1.0F);
  m_panelShadow = request.panelShadow;
  m_contactShadow = request.contactShadow;
  m_maxExtent = request.maxExtent;
  m_barMainStartClearance = request.barMainStartClearance;
  m_barMainEndClearance = request.barMainEndClearance;
  m_scrollState = {};
  m_closing = false;
  m_revealProgress = wasOpenAndVisible ? 1.0F : 0.0F;
  m_openAnimationPending = !wasOpenAndVisible;
  m_cards.clear();
  m_cards.reserve(request.items.size());
  for (auto& item : request.items) {
    m_cards.push_back(CardEntry{.item = std::move(item)});
  }

  const float attachedRadius = Style::scaledRadiusXl(m_contentScale);
  const PreviewMetrics metrics = computeMetrics(m_cards.size(), m_vertical, m_contentScale, m_maxExtent);
  const bool verticalBar = (m_barPosition == "left" || m_barPosition == "right");
  const float contentMain = verticalBar ? metrics.contentHeight : metrics.contentWidth;
  const float requiredClearance =
      (contentMain * 0.5F) + (attachedRadius * 2.0F) + std::round(Style::spaceSm * m_contentScale);
  m_concaveStart = m_barMainStartClearance >= requiredClearance;
  m_concaveEnd = m_barMainEndClearance >= requiredClearance;
  m_chrome = computeAttachedChrome(
      metrics.contentWidth, metrics.contentHeight, m_barPosition, attachedRadius, m_concaveStart, m_concaveEnd,
      m_shadowConfig, m_panelShadow
  );

  PopupSurfaceConfig popupCfg{
      .anchorX = request.anchor.x,
      .anchorY = request.anchor.y,
      .anchorWidth = std::max(1, request.anchor.width),
      .anchorHeight = std::max(1, request.anchor.height),
      .width = m_chrome.surfaceWidth,
      .height = m_chrome.surfaceHeight,
      .anchor = request.placement.anchor,
      .gravity = request.placement.gravity,
      .constraintAdjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X
          | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y
          | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X
          | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y,
      .offsetX = request.placement.offsetX,
      .offsetY = request.placement.offsetY,
      .serial = 0,
      .grab = false,
      .reactive = true,
  };
  popup_chrome::applyToConfig(popupCfg, m_chrome, request.placement.chromeAttachment);

  m_surface = std::make_unique<PopupSurface>(m_wayland);
  m_surface->setRenderContext(&m_renderContext);
  m_surface->setAnimationManager(&m_animations);

  m_surface->setConfigureCallback([this](std::uint32_t, std::uint32_t) {
    if (m_surface != nullptr) {
      m_surface->requestLayout();
    }
  });

  m_surface->setPrepareFrameCallback([this](bool needsUpdate, bool needsLayout) {
    if (m_surface == nullptr) {
      return;
    }
    const auto width = m_surface->width();
    const auto height = m_surface->height();
    if (width == 0 || height == 0) {
      return;
    }
    m_renderContext.makeCurrent(m_surface->renderTarget());

    const bool needsSceneBuild = m_sceneRoot == nullptr
        || static_cast<std::uint32_t>(std::round(m_sceneRoot->width())) != width
        || static_cast<std::uint32_t>(std::round(m_sceneRoot->height())) != height;
    if (needsSceneBuild || needsLayout) {
      rebuildScene();
    } else if (needsUpdate) {
      uploadThumbnails(m_surface->renderTarget().renderer());
    }
  });

  m_surface->setDismissedCallback([this] {
    const std::weak_ptr<bool> alive = m_alive;
    DeferredCall::callLater([this, alive] {
      const auto token = alive.lock();
      if (token == nullptr || !*token) {
        return;
      }
      close();
    });
  });

  if (request.parentSurface != nullptr) {
    m_parentSurface = request.parentSurface;
  }

  const bool initialized = request.parent.xdgSurface != nullptr
      ? m_surface->initializeAsChild(request.parent.xdgSurface, request.parent.output, popupCfg)
      : m_surface->initialize(request.parent.attach, request.parent.output, popupCfg);
  if (!initialized) {
    kLog.warn("failed to create taskbar window preview popup");
    releaseAttachedPopup();
    m_surface.reset();
    m_cards.clear();
    return;
  }

  popup_chrome::setContentInputRegion(*m_surface, m_chrome);
  m_wlSurface = m_surface->wlSurface();
  m_paletteConn = paletteChanged().connect([this] { requestRedraw(); });

  m_surface->requestLayout();
  enqueueMissingThumbnails();
}

void TaskbarWindowPreviewPopup::updateItems(std::vector<TaskbarWindowPreviewItem> items) {
  if (!isOpen()) {
    return;
  }
  if (items.empty()) {
    closeAnimated();
    return;
  }

  std::vector<CardEntry> nextCards;
  nextCards.reserve(items.size());
  for (auto& item : items) {
    CardEntry entry{.item = std::move(item)};
    for (const auto& existing : m_cards) {
      if (existing.item.key == entry.item.key && existing.thumbnail != nullptr) {
        entry.thumbnail = existing.thumbnail;
        break;
      }
    }
    nextCards.push_back(std::move(entry));
  }
  m_cards = std::move(nextCards);

  const float attachedRadius = Style::scaledRadiusXl(m_contentScale);
  const PreviewMetrics metrics = computeMetrics(m_cards.size(), m_vertical, m_contentScale, m_maxExtent);
  const bool verticalBar = (m_barPosition == "left" || m_barPosition == "right");
  const float contentMain = verticalBar ? metrics.contentHeight : metrics.contentWidth;
  const float requiredClearance =
      (contentMain * 0.5F) + (attachedRadius * 2.0F) + std::round(Style::spaceSm * m_contentScale);
  m_concaveStart = m_barMainStartClearance >= requiredClearance;
  m_concaveEnd = m_barMainEndClearance >= requiredClearance;
  m_chrome = computeAttachedChrome(
      metrics.contentWidth, metrics.contentHeight, m_barPosition, attachedRadius, m_concaveStart, m_concaveEnd,
      m_shadowConfig, m_panelShadow
  );

  if (m_surface != nullptr) {
    if (m_surface->width() != m_chrome.surfaceWidth || m_surface->height() != m_chrome.surfaceHeight) {
      m_surface->resize(m_chrome.surfaceWidth, m_chrome.surfaceHeight, false);
      popup_chrome::setContentInputRegion(*m_surface, m_chrome);
    }
    m_sceneRoot.reset();
    m_revealClipNode = nullptr;
    m_revealContentNode = nullptr;
    m_panelShadowNode = nullptr;
    m_bgNode = nullptr;
    m_panelContactShadowNode = nullptr;
    m_scrollView = nullptr;
    m_cardsContainer = nullptr;
    m_surface->requestLayout();
  }

  cancelThumbnailCaptures();
  enqueueMissingThumbnails();
}

void TaskbarWindowPreviewPopup::closeAnimated() {
  if (!isOpen() || m_closing) {
    return;
  }
  m_closing = true;
  m_inputDispatcher.setSceneRoot(nullptr);
  m_animations.cancelForOwner(this);
  const std::weak_ptr<bool> alive = m_alive;
  m_revealAnimId = m_animations.animate(
      m_revealProgress, 0.0F, Style::animNormal, Easing::EaseInOutQuad, [this](float v) { applyReveal(v); },
      [this, alive] {
        DeferredCall::callLater([this, alive] {
          const auto token = alive.lock();
          if (token == nullptr || !*token) {
            return;
          }
          if (m_closing) {
            close();
          }
        });
      },
      this
  );
  if (m_surface != nullptr) {
    m_surface->requestFrameTick();
  }
}

void TaskbarWindowPreviewPopup::close() {
  const bool wasOpen = m_surface != nullptr;
  m_animations.cancelForOwner(this);
  m_revealAnimId = 0;
  m_openAnimationPending = false;
  m_closing = false;
  m_revealProgress = 0.0F;
  cancelThumbnailCaptures();
  m_paletteConn.disconnect();
  m_inputDispatcher.setSceneRoot(nullptr);
  m_revealClipNode = nullptr;
  m_revealContentNode = nullptr;
  m_panelShadowNode = nullptr;
  m_bgNode = nullptr;
  m_panelContactShadowNode = nullptr;
  m_scrollView = nullptr;
  m_cardsContainer = nullptr;
  m_sceneRoot.reset();
  m_surface.reset();
  m_wlSurface = nullptr;
  m_pointerInside = false;
  m_cards.clear();
  releaseAttachedPopup();
  if (wasOpen && m_onDismissed) {
    m_onDismissed();
  }
}

void TaskbarWindowPreviewPopup::releaseAttachedPopup() { m_parentSurface = nullptr; }

void TaskbarWindowPreviewPopup::startOpenAnimation() {
  m_animations.cancelForOwner(this);
  m_revealProgress = 0.0F;
  m_revealAnimId = m_animations.animate(
      m_revealProgress, 1.0F, Style::animNormal, Easing::EaseOutCubic, [this](float v) { applyReveal(v); }, {}, this
  );
  if (m_surface != nullptr) {
    m_surface->requestFrameTick();
  }
}

void TaskbarWindowPreviewPopup::applyReveal(float progress) {
  m_revealProgress = std::clamp(progress, 0.0F, 1.0F);
  if (m_revealContentNode == nullptr) {
    return;
  }

  const float panelW = m_chrome.contentWidth;
  const float panelH = m_chrome.contentHeight;
  const auto dir = attached_panel::revealDirection(m_barPosition);
  const float travelX = (dir == AttachedRevealDirection::Left || dir == AttachedRevealDirection::Right)
      ? panelW * (1.0F - m_revealProgress)
      : 0.0F;
  const float travelY = (dir == AttachedRevealDirection::Up || dir == AttachedRevealDirection::Down)
      ? panelH * (1.0F - m_revealProgress)
      : 0.0F;

  float offsetX = 0.0F;
  float offsetY = 0.0F;
  switch (dir) {
  case AttachedRevealDirection::Down:
    offsetY = -travelY;
    break;
  case AttachedRevealDirection::Up:
    offsetY = travelY;
    break;
  case AttachedRevealDirection::Right:
    offsetX = -travelX;
    break;
  case AttachedRevealDirection::Left:
    offsetX = travelX;
    break;
  }

  m_revealContentNode->setPosition(offsetX, offsetY);
  if (m_panelShadowNode != nullptr) {
    m_panelShadowNode->setOpacity(m_revealProgress);
  }
  if (m_panelContactShadowNode != nullptr) {
    m_panelContactShadowNode->setOpacity(m_revealProgress);
  }
  requestRedraw();
}

void TaskbarWindowPreviewPopup::rebuildScene() {
  if (m_surface == nullptr) {
    return;
  }

  UiPhaseScope layoutPhase(UiPhase::Layout);

  const auto fw = static_cast<float>(m_surface->width());
  const auto fh = static_cast<float>(m_surface->height());
  const float scale = m_contentScale;
  const float attachedRadius = Style::scaledRadiusXl(scale);
  const PreviewMetrics metrics = computeMetrics(m_cards.size(), m_vertical, scale, m_maxExtent);

  const bool barIsVertical = (m_barPosition == "left" || m_barPosition == "right");
  const bool barIsBottom = (m_barPosition == "bottom");
  const bool barIsRight = (m_barPosition == "right");

  const float panelX = m_chrome.contentX();
  const float panelY = m_chrome.contentY();
  const float panelW = m_chrome.contentWidth;
  const float panelH = m_chrome.contentHeight;

  const float startExt = m_concaveStart ? attachedRadius : 0.0F;
  const float endExt = m_concaveEnd ? attachedRadius : 0.0F;
  const float bgX = barIsVertical ? panelX : panelX - startExt;
  const float bgY = barIsVertical ? panelY - startExt : panelY;
  const float bgW = barIsVertical ? panelW : panelW + startExt + endExt;
  const float bgH = barIsVertical ? panelH + startExt + endExt : panelH;
  const CornerShapes corners = previewCornerShapes(m_barPosition, m_concaveStart, m_concaveEnd);
  const RectInsets logicalInset = previewLogicalInset(m_barPosition, attachedRadius, m_concaveStart, m_concaveEnd);

  m_sceneRoot = std::make_unique<Node>();
  m_sceneRoot->setSize(fw, fh);

  auto revealClip = std::make_unique<Node>();
  revealClip->setPosition(0.0F, 0.0F);
  revealClip->setFrameSize(fw, fh);
  revealClip->setClipChildren(true);
  m_revealClipNode = revealClip.get();

  auto revealContent = std::make_unique<Node>();
  revealContent->setPosition(0.0F, 0.0F);
  revealContent->setFrameSize(fw, fh);
  m_revealContentNode = revealContent.get();

  const bool showShadow = m_panelShadow && surface_shadow::enabled(true, m_shadowConfig);
  if (showShadow) {
    const auto shadowOff = shadowDirectionOffset(m_shadowConfig.direction);
    auto shadowNode = std::make_unique<RectNode>();
    shadowNode->setPosition(bgX + static_cast<float>(shadowOff.x), bgY + static_cast<float>(shadowOff.y));
    shadowNode->setSize(bgW, bgH);
    shadowNode->setStyle(
        surface_shadow::style(
            m_shadowConfig, m_backgroundOpacity,
            surface_shadow::Shape{
                .corners = corners,
                .logicalInset = logicalInset,
                .radius = Radii{attachedRadius, attachedRadius, attachedRadius, attachedRadius},
            }
        )
    );
    m_panelShadowNode = shadowNode.get();
    m_revealContentNode->addChild(std::move(shadowNode));
  } else {
    m_panelShadowNode = nullptr;
  }

  auto bgBox = ui::box({
      .out = &m_bgNode,
      .fill = colorSpecFromRole(ColorRole::Surface, m_backgroundOpacity),
      .width = bgW,
      .height = bgH,
      .participatesInLayout = false,
  });
  bgBox->setPosition(bgX, bgY);
  bgBox->setCornerShapes(corners);
  bgBox->setLogicalInset(logicalInset);
  bgBox->setRadii(Radii{attachedRadius, attachedRadius, attachedRadius, attachedRadius});
  m_revealContentNode->addChild(std::move(bgBox));

  // Contact shadow along the bar-touching edge, only when barConfig.contactShadow is enabled
  // (matching PanelManager's attached panels).
  if (m_contactShadow) {
    const float contactThickness =
        std::min(std::max(kContactShadowBaseThickness * scale, attachedRadius * 2.0F), barIsVertical ? bgW : bgH);
    float contactX = bgX;
    float contactY = bgY;
    float contactW = bgW;
    float contactH = bgH;
    if (barIsVertical) {
      contactW = contactThickness;
      if (barIsRight) {
        contactX = bgX + bgW - contactThickness;
      }
    } else {
      contactH = contactThickness;
      if (barIsBottom) {
        contactY = bgY + bgH - contactThickness;
      }
    }

    const float contactAlpha = 0.16F * m_backgroundOpacity;
    const bool darkAtStart = !(barIsBottom || barIsRight);
    const Color darkColor = rgba(0.0F, 0.0F, 0.0F, contactAlpha);
    const Color clearGradient = rgba(0.0F, 0.0F, 0.0F, 0.0F);
    const Color startColor = darkAtStart ? darkColor : clearGradient;
    const Color endColor = darkAtStart ? clearGradient : darkColor;

    auto contactNode = std::make_unique<RectNode>();
    contactNode->setPosition(contactX, contactY);
    contactNode->setSize(contactW, contactH);
    contactNode->setStyle(
        RoundedRectStyle{
            .fill = startColor,
            .border = clearColor(),
            .fillMode = FillMode::LinearGradient,
            .gradientDirection = barIsVertical ? GradientDirection::Horizontal : GradientDirection::Vertical,
            .gradientStops =
                {GradientStop{0.0F, startColor}, GradientStop{0.0F, startColor}, GradientStop{1.0F, endColor},
                 GradientStop{1.0F, endColor}},
            .corners = corners,
            .logicalInset = logicalInset,
            .radius = Radii{attachedRadius, attachedRadius, attachedRadius, attachedRadius},
            .softness = 1.0F,
            .borderWidth = 0.0F,
        }
    );
    m_panelContactShadowNode = contactNode.get();
    m_revealContentNode->addChild(std::move(contactNode));
  } else {
    m_panelContactShadowNode = nullptr;
  }

  auto scrollView = std::make_unique<ScrollView>();
  scrollView->setPosition(panelX, panelY);
  scrollView->setSize(panelW, panelH);
  scrollView->setOrientation(m_vertical ? ScrollOrientation::Vertical : ScrollOrientation::Horizontal);
  scrollView->setContentScale(scale);
  scrollView->setViewportPaddingH(0.0F);
  scrollView->setViewportPaddingV(0.0F);
  scrollView->clearFill();
  scrollView->clearBorder();
  scrollView->setRadius(0.0F);
  scrollView->bindState(&m_scrollState);
  scrollView->setScrollbarVisible(true);
  scrollView->setScrollbarInsetV(attachedRadius);

  auto container = ui::flex(
      m_vertical ? FlexDirection::Vertical : FlexDirection::Horizontal,
      {
          .align = FlexAlign::Start,
          .justify = FlexJustify::Start,
          .gap = metrics.cardGap,
          .padding = metrics.outerPad,
      }
  );
  m_cardsContainer = container.get();

  Renderer& renderer = m_surface->renderTarget().renderer();
  const float headerIconSize = std::round(kHeaderIconSizeBase * scale);
  const float fallbackIconSize = std::round(kFallbackIconSizeBase * scale);
  const float closeSize = std::round(kCloseButtonSizeBase * scale);
  const float closeHitSlop = std::round(Style::spaceXs * scale);

  for (std::size_t i = 0; i < m_cards.size(); ++i) {
    auto& card = m_cards[i];
    card.thumbnailUploaded = false;

    auto cardArea = ui::inputArea({});
    cardArea->setFrameSize(metrics.cardWidth, metrics.cardHeight);
    cardArea->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_MIDDLE}));
    cardArea->setCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
    card.cardArea = cardArea.get();

    const std::weak_ptr<bool> alive = m_alive;
    const ToplevelInfo infoCopy = card.item.info;
    cardArea->setOnClick([this, alive, infoCopy](const InputArea::PointerData& data) {
      const auto token = alive.lock();
      if (token == nullptr || !*token) {
        return;
      }
      if (data.button == BTN_MIDDLE) {
        if (m_onClose) {
          m_onClose(infoCopy);
        }
        return;
      }
      if (data.button == BTN_LEFT) {
        auto onActivate = m_onActivate;
        close();
        if (onActivate) {
          onActivate(infoCopy);
        }
      }
    });

    cardArea->setOnEnter([this, i](const InputArea::PointerData&) {
      if (i < m_cards.size()) {
        m_cards[i].hovered = true;
        applyCardVisualState(m_cards[i]);
        requestRedraw();
      }
    });
    cardArea->setOnLeave([this, i] {
      if (i < m_cards.size()) {
        m_cards[i].hovered = false;
        applyCardVisualState(m_cards[i]);
        requestRedraw();
      }
    });

    auto cardBox = ui::box({
        .out = &card.cardBox,
        .fill = colorSpecFromRole(ColorRole::SurfaceContainer, m_cardOpacity),
        .styleRadius = Style::radiusMd,
        .styleRadiusScale = scale,
        .width = metrics.cardWidth,
        .height = metrics.cardHeight,
        .participatesInLayout = false,
        .configure = [](Box& b) { b.setClipChildren(true); },
    });

    auto cardColumn = ui::column({
        .align = FlexAlign::Stretch,
        .justify = FlexJustify::Start,
        .gap = metrics.headerGap,
        .padding = metrics.cardPad,
        .width = metrics.cardWidth,
        .height = metrics.cardHeight,
    });

    // Header row: small icon + window title + close button
    auto headerRow = ui::row({
        .align = FlexAlign::Center,
        .justify = FlexJustify::Start,
        .gap = std::round(Style::spaceXs * scale),
        .width = metrics.previewWidth,
        .height = metrics.headerHeight,
    });

    auto headerIcon = ui::image({
        .fit = ImageFit::Contain,
        .width = headerIconSize,
        .height = headerIconSize,
        .visible = false,
    });
    headerIcon->setAppIconColorization(m_appIconColorizeTint);
    bool hasHeaderIcon = false;
    if (card.item.iconPixels != nullptr
        && card.item.iconPixels->width > 0
        && card.item.iconPixels->height > 0
        && !card.item.iconPixels->rgba.empty()) {
      hasHeaderIcon = headerIcon->setSourceRaw(
          renderer, card.item.iconPixels->rgba.data(), card.item.iconPixels->rgba.size(), card.item.iconPixels->width,
          card.item.iconPixels->height, card.item.iconPixels->width * 4, PixmapFormat::RGBA
      );
    } else if (!card.item.iconPath.empty()) {
      const int pxSize = static_cast<int>(std::lround(headerIconSize * m_surface->effectiveBufferScale()));
      hasHeaderIcon = headerIcon->setSourceFile(renderer, card.item.iconPath, {.targetSize = pxSize, .mipmap = true});
    }
    headerIcon->setVisible(hasHeaderIcon);
    headerRow->addChild(std::move(headerIcon));

    const std::string displayTitle = !card.item.title.empty() ? card.item.title : card.item.appLabel;
    headerRow->addChild(
        ui::label({
            .out = &card.titleLabel,
            .text = displayTitle,
            .fontSize = Style::fontSizeCaption * scale,
            .fontWeight = FontWeight::Medium,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxLines = 1,
            .ellipsize = TextEllipsize::End,
            .flexGrow = 1.0F,
        })
    );

    auto closeBtn = ui::button({
        .out = &card.closeButton,
        .glyph = "close",
        .glyphSize = Style::fontSizeCaption * scale,
        .controlHeight = closeSize,
        .variant = ButtonVariant::Ghost,
        .padding = 0.0F,
        .width = closeSize,
        .height = closeSize,
        .onClick = [this, alive, infoCopy] {
          const auto token = alive.lock();
          if (token == nullptr || !*token) {
            return;
          }
          if (m_onClose) {
            m_onClose(infoCopy);
          }
        },
    });
    closeBtn->inputArea()->setHitTestOutset(
        HitTestOutset{
            .left = closeHitSlop,
            .top = closeHitSlop,
            .right = closeHitSlop,
            .bottom = closeHitSlop,
        }
    );
    closeBtn->setOnEnter([this, i] {
      if (i < m_cards.size()) {
        m_cards[i].hovered = true;
        applyCardVisualState(m_cards[i]);
        requestRedraw();
      }
    });
    closeBtn->setOnLeave([this, i] {
      if (i < m_cards.size()) {
        m_cards[i].hovered = false;
        applyCardVisualState(m_cards[i]);
        requestRedraw();
      }
    });
    headerRow->addChild(std::move(closeBtn));
    cardColumn->addChild(std::move(headerRow));

    // Preview host box
    auto previewHost = ui::box({
        .fill = colorSpecFromRole(ColorRole::SurfaceContainerLow, m_cardOpacity),
        .styleRadius = Style::radiusSm,
        .styleRadiusScale = scale,
        .width = metrics.previewWidth,
        .height = metrics.previewHeight,
        .configure = [](Box& b) { b.setClipChildren(true); },
    });

    auto thumbImg = ui::image({
        .out = &card.thumbnailImage,
        .fit = ImageFit::Contain,
        .visible = false,
        .participatesInLayout = false,
    });
    thumbImg->setPosition(0.0F, 0.0F);
    thumbImg->setSize(metrics.previewWidth, metrics.previewHeight);
    previewHost->addChild(std::move(thumbImg));

    auto fallbackIcon = ui::image({
        .out = &card.iconImage,
        .fit = ImageFit::Contain,
        .visible = false,
        .participatesInLayout = false,
    });
    fallbackIcon->setAppIconColorization(m_appIconColorizeTint);
    fallbackIcon->setPosition(
        std::round((metrics.previewWidth - fallbackIconSize) * 0.5F),
        std::round((metrics.previewHeight - fallbackIconSize) * 0.5F)
    );
    fallbackIcon->setSize(fallbackIconSize, fallbackIconSize);
    bool hasFallbackIcon = false;
    if (card.item.iconPixels != nullptr
        && card.item.iconPixels->width > 0
        && card.item.iconPixels->height > 0
        && !card.item.iconPixels->rgba.empty()) {
      hasFallbackIcon = fallbackIcon->setSourceRaw(
          renderer, card.item.iconPixels->rgba.data(), card.item.iconPixels->rgba.size(), card.item.iconPixels->width,
          card.item.iconPixels->height, card.item.iconPixels->width * 4, PixmapFormat::RGBA
      );
    } else if (!card.item.iconPath.empty()) {
      const int pxSize = static_cast<int>(std::lround(fallbackIconSize * m_surface->effectiveBufferScale()));
      hasFallbackIcon =
          fallbackIcon->setSourceFile(renderer, card.item.iconPath, {.targetSize = pxSize, .mipmap = true});
    }
    fallbackIcon->setVisible(hasFallbackIcon);
    previewHost->addChild(std::move(fallbackIcon));

    auto fallbackGlyph = ui::glyph({
        .out = &card.fallbackGlyph,
        .glyph = "app-window",
        .glyphSize = fallbackIconSize,
        .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
        .visible = !hasFallbackIcon,
        .participatesInLayout = false,
    });
    fallbackGlyph->setPosition(
        std::round((metrics.previewWidth - fallbackIconSize) * 0.5F),
        std::round((metrics.previewHeight - fallbackIconSize) * 0.5F)
    );
    fallbackGlyph->setSize(fallbackIconSize, fallbackIconSize);
    previewHost->addChild(std::move(fallbackGlyph));

    if (card.item.minimized) {
      const float pillW = std::round(24.0F * scale);
      const float pillH = std::round(3.0F * scale);
      auto minIndicator = ui::box({
          .out = &card.minimizeIndicator,
          .fill = colorSpecFromRole(ColorRole::Secondary),
          .radius = pillH * 0.5F,
          .participatesInLayout = false,
      });
      minIndicator->setPosition(
          std::round((metrics.previewWidth - pillW) * 0.5F), std::round(metrics.previewHeight - pillH - (4.0F * scale))
      );
      minIndicator->setSize(pillW, pillH);
      previewHost->addChild(std::move(minIndicator));
    }

    cardColumn->addChild(std::move(previewHost));
    cardBox->addChild(std::move(cardColumn));
    cardArea->addChild(std::move(cardBox));
    applyCardVisualState(card);
    container->addChild(std::move(cardArea));
  }

  scrollView->content()->addChild(std::move(container));
  scrollView->layout(renderer);
  m_scrollView = scrollView.get();

  m_revealContentNode->addChild(std::move(scrollView));
  uploadThumbnails(renderer);

  m_revealClipNode->addChild(std::move(revealContent));
  m_sceneRoot->addChild(std::move(revealClip));

  applyReveal(m_revealProgress);
  if (m_openAnimationPending) {
    m_openAnimationPending = false;
    startOpenAnimation();
  }

  m_inputDispatcher.setSceneRoot(m_sceneRoot.get());
  m_inputDispatcher.setCursorShapeCallback([this](std::uint32_t serial, std::uint32_t shape) {
    m_wayland.setCursorShape(serial, shape);
  });
  m_surface->setSceneRoot(m_sceneRoot.get());
}

void TaskbarWindowPreviewPopup::applyCardVisualState(CardEntry& card) {
  if (card.cardBox == nullptr) {
    return;
  }
  if (card.hovered) {
    card.cardBox->setFill(colorSpecFromRole(ColorRole::SurfaceContainerHigh, std::min(1.0F, m_cardOpacity + 0.08F)));
  } else {
    card.cardBox->setFill(colorSpecFromRole(ColorRole::SurfaceContainer, m_cardOpacity));
  }

  if (card.item.active) {
    card.cardBox->setBorder(colorSpecFromRole(ColorRole::Primary), std::max(1.5F, Style::borderWidth * 1.5F));
  } else if (card.hovered) {
    card.cardBox->setBorder(colorSpecFromRole(ColorRole::OutlineVariant), Style::borderWidth);
  } else {
    card.cardBox->setBorder(
        scaleAlpha(colorSpecFromRole(ColorRole::OutlineVariant), Style::disabledOutlineAlpha), Style::borderWidth
    );
  }
}

void TaskbarWindowPreviewPopup::uploadThumbnails(Renderer& renderer) {
  for (auto& card : m_cards) {
    if (card.thumbnailUploaded || card.thumbnail == nullptr || card.thumbnailImage == nullptr) {
      continue;
    }
    if (card.thumbnail->width <= 0 || card.thumbnail->height <= 0 || card.thumbnail->rgba.empty()) {
      continue;
    }
    const bool loaded = card.thumbnailImage->setSourceRaw(
        renderer, card.thumbnail->rgba.data(), card.thumbnail->rgba.size(), card.thumbnail->width,
        card.thumbnail->height, card.thumbnail->width * 4, PixmapFormat::RGBA, true
    );
    card.thumbnailImage->setVisible(loaded);
    if (loaded) {
      if (card.iconImage != nullptr) {
        card.iconImage->setVisible(false);
      }
      if (card.fallbackGlyph != nullptr) {
        card.fallbackGlyph->setVisible(false);
      }
      card.thumbnailUploaded = true;
    }
  }
}

void TaskbarWindowPreviewPopup::enqueueMissingThumbnails() {
  if (!isOpen() || m_thumbnailCapture == nullptr || !m_thumbnailCapture->available()) {
    return;
  }

  const float renderScale = m_surface != nullptr ? m_surface->effectiveBufferScale() : 1.0F;
  const float previewLogicalW = std::max(
      1.0F, std::round(kCardWidthBase * m_contentScale) - (std::round(Style::spaceXs * m_contentScale) * 2.0F)
  );
  const int targetW =
      std::clamp(static_cast<int>(std::lround(previewLogicalW * renderScale)), kMinThumbnailWidth, kMaxThumbnailWidth);
  const int targetH = std::max(1, static_cast<int>(std::lround(static_cast<float>(targetW) * 9.0F / 16.0F)));

  for (const auto& card : m_cards) {
    if (card.thumbnail != nullptr || card.item.minimized || card.item.captureHandle == 0) {
      continue;
    }
    if (card.item.key == m_inFlightThumbnailKey) {
      continue;
    }
    const bool alreadyQueued =
        std::ranges::any_of(m_thumbnailQueue, [&](const ThumbnailRequest& req) { return req.key == card.item.key; });
    if (!alreadyQueued) {
      m_thumbnailQueue.push_back(
          ThumbnailRequest{
              .key = card.item.key,
              .captureHandle = card.item.captureHandle,
              .width = targetW,
              .height = targetH,
          }
      );
    }
  }

  captureNextThumbnail();
}

void TaskbarWindowPreviewPopup::captureNextThumbnail() {
  if (!isOpen() || m_thumbnailCapture == nullptr || m_thumbnailCapture->busy()) {
    return;
  }

  while (!m_thumbnailQueue.empty()) {
    ThumbnailRequest req = std::move(m_thumbnailQueue.front());
    m_thumbnailQueue.pop_front();

    const auto found = std::ranges::find_if(m_cards, [&](const CardEntry& card) {
      return card.item.key == req.key && !card.item.minimized;
    });
    if (found == m_cards.end()) {
      continue;
    }

    auto* handle = reinterpret_cast<ext_foreign_toplevel_handle_v1*>(req.captureHandle);
    bool handleIsLive = false;
    m_platform.foreignToplevels().visitExtToplevelHandles([&](ext_foreign_toplevel_handle_v1* live) {
      handleIsLive |= (live == handle);
    });
    if (!handleIsLive) {
      continue;
    }

    m_inFlightThumbnailKey = req.key;
    const std::weak_ptr<bool> alive = m_alive;
    m_thumbnailCapture->capture(
        handle, req.width, req.height,
        [this, alive, key = std::move(req.key)](std::optional<ScreencopyImage> image, std::string error) {
          const auto token = alive.lock();
          if (token == nullptr || !*token) {
            return;
          }
          if (!error.empty()) {
            kLog.debug("preview thumbnail capture skipped for {}: {}", key, error);
          } else if (isOpen() && image.has_value()) {
            auto thumbnail = std::make_shared<ScreencopyImage>(std::move(*image));
            for (auto& card : m_cards) {
              if (card.item.key == key) {
                card.thumbnail = thumbnail;
                card.thumbnailUploaded = false;
              }
            }
            if (m_surface != nullptr) {
              m_surface->requestUpdate();
            }
          }
          m_inFlightThumbnailKey.clear();
          captureNextThumbnail();
        }
    );
    return;
  }
}

void TaskbarWindowPreviewPopup::cancelThumbnailCaptures() {
  m_thumbnailQueue.clear();
  m_inFlightThumbnailKey.clear();
  if (m_thumbnailCapture != nullptr) {
    m_thumbnailCapture->cancelInFlight();
  }
}

void TaskbarWindowPreviewPopup::requestRedraw() {
  if (m_surface != nullptr) {
    m_surface->requestRedraw();
  }
}

bool TaskbarWindowPreviewPopup::onPointerEvent(const PointerEvent& event) {
  if (!isOpen() || m_closing) {
    return false;
  }

  const bool onPopup = (event.surface != nullptr && event.surface == m_wlSurface);
  if (!onPopup && !m_pointerInside) {
    return false;
  }

  const auto localX = static_cast<float>(event.sx);
  const auto localY = static_cast<float>(event.sy);

  switch (event.type) {
  case PointerEvent::Type::Enter:
    if (onPopup) {
      m_pointerInside = true;
      m_inputDispatcher.pointerEnter(localX, localY, event.serial);
      if (m_onPointerEnter) {
        m_onPointerEnter();
      }
      return true;
    }
    break;
  case PointerEvent::Type::Leave:
    if (onPopup) {
      m_pointerInside = false;
      m_inputDispatcher.pointerLeave();
      if (m_onPointerLeave) {
        m_onPointerLeave();
      }
      return true;
    }
    break;
  case PointerEvent::Type::Motion:
    if (onPopup) {
      m_pointerInside = true;
      m_inputDispatcher.pointerMotion(localX, localY, 0);
      return true;
    }
    break;
  case PointerEvent::Type::Button:
    if (onPopup) {
      m_inputDispatcher.pointerButton(
          localX, localY, event.button, event.pressed, event.serial, event.time, event.touch
      );
      return true;
    }
    break;
  case PointerEvent::Type::Axis:
    if (onPopup) {
      m_inputDispatcher.pointerAxis(
          localX, localY, event.axis, event.axisSource, event.axisValue, event.axisDiscrete, event.axisValue120,
          event.axisLines
      );
      requestRedraw();
      return true;
    }
    break;
  default:
    break;
  }

  return false;
}
