# kbm2pad (fase 1)

Plugin de GoldHEN que traduce un teclado y un ratón USB a un mando, dentro del juego.
Hookea `scePadRead` y `scePadReadState` y mezcla lo leído de `libSceMouse` y `libSceKeyboard`.

## Compilar (con el CI del repo oficial)
1. Haz fork de `GoldHEN/GoldHEN_Plugins_Repository`.
2. Copia esta carpeta como `plugin_src/kbm2pad/` (con `Makefile`, `source/`, `include/`).
3. Sube el cambio: el workflow `CI.yml` compila todos los plugins y deja los `.prx` como artefacto.
4. Si el hook normal no se dispara, vuelve a compilar con `-DKBM_EXT_STYLE=1` (ver abajo).

## Instalar
- Copia `kbm2pad.prx` a `/data/GoldHEN/plugins/`.
- En `/data/GoldHEN/plugins.ini` añade, bajo el título del juego (o `[default]`):

```
[CUSA00000]
/data/GoldHEN/plugins/kbm2pad.prx
```

## Controles por defecto
| Entrada | Mando |
|---|---|
| W A S D | Stick izquierdo |
| Movimiento del ratón | Stick derecho |
| Clic izquierdo / derecho | R2 / L2 |
| Clic central | R3 |
| Botones laterales | L1 / R1 |
| Rueda arriba / abajo | D-pad arriba / abajo |
| Espacio / Ctrl izq. / E / Q | Cruz / Círculo / Cuadrado / Triángulo |
| Shift izq. | L3 |
| Enter o Esc | Options |
| Tab | Panel táctil |
| Flechas | D-pad |
| F10 | Activa o desactiva el plugin |

El stick del teclado o ratón solo se aplica si el stick del mando real está en reposo.
Por ahora hace falta un mando conectado (fase 2: simularlo si no hay).

## Configuración opcional: `/data/GoldHEN/kbm2pad.ini`
```
enableMouse=1
enableKeyboard=1
sensitivity=60
deadzoneComp=0
```
- `sensitivity` va en décimas: 60 = movimiento del ratón x 6.0.
- `deadzoneComp` se suma a la inclinación del stick para saltar la zona muerta del juego (prueba 13).

## Qué mirar en la prueba
Log en `/data/GoldHEN/kbm2pad.log` (y en klog). Busca, en orden:
1. `hooks instalados`
2. `hook scePadReadState DISPARADO` o `hook scePadRead DISPARADO`
3. `sceMouseOpen(...) = 0x...` y `sceKeyboardOpen(...) = 0x...` (>= 0 es éxito)
4. Líneas `estado:` cada ~600 lecturas, con `dx`, `dy` y `conectado`

Si los hooks no se disparan, compila con `-DKBM_EXT_STYLE=1`. Si no aparece el ratón o el teclado,
manda el log completo y el título del juego.

## Licencia
GPLv3, como el repo de plugins del que parte el patrón de hook (`gamepad_helper`, jocover).
