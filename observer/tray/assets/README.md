# Shin Tray Mark

[ShinTrayTemplate.png](ShinTrayTemplate.png) is a transparent monochrome
adaptation of the project owner's `shin-symbol-boldest-sand-glow.png`.
It was generated with image_gen on 2026-10-08. The simplified mark keeps
the four-point star, stem and leaves inside one ring. Wide gaps keep the
shapes legible at menu bar size. macOS tints the alpha mask for light and
dark appearances.

ImageIO decodes the 1254 px image as a 64 px thumbnail for a 20 pt template.
When an update is available, the [status item](../status_item.h) draws
an upward arrow in the top right of the same template. The status item keeps its square slot in both states.
Status and command icons are runtime SF Symbols, not generated bitmap assets.
