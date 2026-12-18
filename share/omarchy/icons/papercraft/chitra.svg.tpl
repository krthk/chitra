<svg xmlns="http://www.w3.org/2000/svg" width="512" height="512" viewBox="0 0 512 512">
  <title>Chitra</title>
  <desc>A lotus seen from above: four front petals in the main color over four paler ones on the diagonals, rimmed in the main color, and at its heart a dark round camera iris, its six blades a pale shade of the highlight, each layer with a hard shadow.</desc>
  <defs>
    <linearGradient id="main" x1="0" y1="0" x2="1" y2="1">
      <stop stop-color="{{ icon_main }}"/>
      <stop offset="1" stop-color="{{ icon_main_end }}"/>
    </linearGradient>
  </defs>
  <!-- The petals behind, each drawn pointing up and turned onto a diagonal:
       paper under a half-strength main color, a paler shade of the front
       petals that hides their shadow, and rimmed in the full main color, which
       outlines them where a light theme's paper is close to its background. -->
  <g fill="{{ icon_shadow }}" stroke="{{ icon_shadow }}" stroke-width="8" stroke-linejoin="round" transform="translate(0 8)">
    <path d="M256 222C353.2 167.4 300.6 106.6 256 66C211.4 106.6 158.8 167.4 256 222Z" transform="rotate(45 256 256)"/>
    <path d="M256 222C353.2 167.4 300.6 106.6 256 66C211.4 106.6 158.8 167.4 256 222Z" transform="rotate(135 256 256)"/>
    <path d="M256 222C353.2 167.4 300.6 106.6 256 66C211.4 106.6 158.8 167.4 256 222Z" transform="rotate(225 256 256)"/>
    <path d="M256 222C353.2 167.4 300.6 106.6 256 66C211.4 106.6 158.8 167.4 256 222Z" transform="rotate(315 256 256)"/>
  </g>
  <g fill="{{ icon_paper }}" stroke="url(#main)" stroke-width="8" stroke-linejoin="round">
    <path d="M256 222C353.2 167.4 300.6 106.6 256 66C211.4 106.6 158.8 167.4 256 222Z" transform="rotate(45 256 256)"/>
    <path d="M256 222C353.2 167.4 300.6 106.6 256 66C211.4 106.6 158.8 167.4 256 222Z" transform="rotate(135 256 256)"/>
    <path d="M256 222C353.2 167.4 300.6 106.6 256 66C211.4 106.6 158.8 167.4 256 222Z" transform="rotate(225 256 256)"/>
    <path d="M256 222C353.2 167.4 300.6 106.6 256 66C211.4 106.6 158.8 167.4 256 222Z" transform="rotate(315 256 256)"/>
  </g>
  <g fill="url(#main)" opacity=".5">
    <path d="M256 222C353.2 167.4 300.6 106.6 256 66C211.4 106.6 158.8 167.4 256 222Z" transform="rotate(45 256 256)"/>
    <path d="M256 222C353.2 167.4 300.6 106.6 256 66C211.4 106.6 158.8 167.4 256 222Z" transform="rotate(135 256 256)"/>
    <path d="M256 222C353.2 167.4 300.6 106.6 256 66C211.4 106.6 158.8 167.4 256 222Z" transform="rotate(225 256 256)"/>
    <path d="M256 222C353.2 167.4 300.6 106.6 256 66C211.4 106.6 158.8 167.4 256 222Z" transform="rotate(315 256 256)"/>
  </g>
  <!-- The front petals; their shadow falls on the petals behind. -->
  <g fill="{{ icon_shadow }}" transform="translate(0 8)">
    <path d="M256 222C361.3 162.5 304.4 96.2 256 52C207.6 96.2 150.7 162.5 256 222Z"/>
    <path d="M256 222C361.3 162.5 304.4 96.2 256 52C207.6 96.2 150.7 162.5 256 222Z" transform="rotate(90 256 256)"/>
    <path d="M256 222C361.3 162.5 304.4 96.2 256 52C207.6 96.2 150.7 162.5 256 222Z" transform="rotate(180 256 256)"/>
    <path d="M256 222C361.3 162.5 304.4 96.2 256 52C207.6 96.2 150.7 162.5 256 222Z" transform="rotate(270 256 256)"/>
  </g>
  <g fill="url(#main)">
    <path d="M256 222C361.3 162.5 304.4 96.2 256 52C207.6 96.2 150.7 162.5 256 222Z"/>
    <path d="M256 222C361.3 162.5 304.4 96.2 256 52C207.6 96.2 150.7 162.5 256 222Z" transform="rotate(90 256 256)"/>
    <path d="M256 222C361.3 162.5 304.4 96.2 256 52C207.6 96.2 150.7 162.5 256 222Z" transform="rotate(180 256 256)"/>
    <path d="M256 222C361.3 162.5 304.4 96.2 256 52C207.6 96.2 150.7 162.5 256 222Z" transform="rotate(270 256 256)"/>
  </g>
  <!-- The iris: a disc in the contrast color, dark in light themes too, with a
       hard shadow. -->
  <circle cx="256" cy="256" r="92" fill="{{ icon_shadow }}" transform="translate(0 8)"/>
  <circle cx="256" cy="256" r="92" fill="{{ icon_contrast }}" stroke="{{ icon_edge }}" stroke-width="3"/>
  <!-- Its six blades: paper under the highlight, pale enough to stand out on
       the dark disc whatever the highlight's hue, cut by a hexagonal opening
       and by each side of the hexagon carried on to the rim, both in the disc's
       color. -->
  <circle cx="256" cy="256" r="79" fill="{{ icon_paper }}"/>
  <circle cx="256" cy="256" r="79" fill="{{ icon_mark }}" opacity=".55"/>
  <path d="M256 225L282.8 240.5L282.8 271.5L256 287L229.2 271.5L229.2 240.5Z" fill="{{ icon_contrast }}"/>
  <path d="M256 225L312.4 192.4M282.8 240.5L339.3 273.1M282.8 271.5L282.8 336.6M256 287L199.6 319.6M229.2 271.5L172.7 238.9M229.2 240.5L229.2 175.4" fill="none" stroke="{{ icon_contrast }}" stroke-width="11"/>
</svg>
