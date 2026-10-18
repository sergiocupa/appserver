//  MIT License – Modified for Mandatory Attribution
//
//  Copyright(c) 2025 Sergio Paludo
//
//  github.com/sergiocupa
//
//  Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files,
//  to use, copy, modify, merge, publish, distribute, and sublicense the software, including for commercial purposes, provided that:
//
//     01. The original author’s credit is retained in all copies of the source code;
//     02. The original author’s credit is included in any code generated, derived, or distributed from this software, including templates, libraries, or code - generating scripts.
//
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED.


import { GetWebApiBaseAddress, SetWebApiBaseAddress } from './components/param/GlobalData.js';


// Pagina servida: usa o mesmo servidor e a mesma porta, inclusive no login automatico.
// O modo de arquivo local conserva o destino de exemplo documentado.
SetWebApiBaseAddress(location.protocol === "http:" || location.protocol === "https:"
    ? location.origin : "http://localhost:1234");


function OnLoadWindow()
{

}
window.onload = OnLoadWindow;



