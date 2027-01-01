<svg xmlns="http://www.w3.org/2000/svg" width="512" height="512" viewBox="0 0 512 512">
  <title>kimv</title>
  <desc>kimv viewfinder frame and K mark drawn in Omarchy Papercraft style using the active theme palette.</desc>
  <defs>
    <linearGradient id="main" x1="0" y1="0" x2="1" y2="1">
      <stop stop-color="{{ icon_main }}"/>
      <stop offset="1" stop-color="{{ icon_main_end }}"/>
    </linearGradient>
  </defs>
  <g transform="translate(256 256) scale(1.2) translate(-256 -256)">
    <rect x="84" y="84" width="344" height="344" rx="26" fill="{{ icon_shadow }}" transform="translate(0 8)"/>
    <rect x="84" y="84" width="344" height="344" rx="26" fill="{{ icon_body }}" stroke="{{ icon_edge }}" stroke-width="3"/>
    <g fill="none" stroke="{{ icon_edge }}" stroke-width="11" stroke-linecap="round" stroke-linejoin="round">
      <path d="M126 168V130H164"/>
      <path d="M348 130H386V168"/>
      <path d="M126 344V382H164"/>
      <path d="M348 382H386V344"/>
    </g>
    <g transform="translate(0 7)" opacity="0.5">
      <rect x="164" y="158" width="42" height="196" rx="21" fill="{{ icon_shadow }}"/>
      <line x1="234" y1="256" x2="314" y2="176" stroke="{{ icon_shadow }}" stroke-width="42" stroke-linecap="round"/>
      <line x1="234" y1="256" x2="314" y2="336" stroke="{{ icon_shadow }}" stroke-width="42" stroke-linecap="round"/>
      <circle cx="334" cy="256" r="18" fill="{{ icon_shadow }}"/>
    </g>
    <rect x="164" y="158" width="42" height="196" rx="21" fill="{{ icon_paper }}"/>
    <line x1="234" y1="256" x2="314" y2="176" stroke="url(#main)" stroke-width="42" stroke-linecap="round"/>
    <line x1="234" y1="256" x2="314" y2="336" stroke="url(#main)" stroke-width="42" stroke-linecap="round"/>
    <circle cx="334" cy="256" r="18" fill="{{ icon_mark }}"/>
  </g>
</svg>
