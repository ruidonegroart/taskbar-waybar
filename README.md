# Taskbar Waybar

**A Waybar fork focused on grouped window management and window previews for Wayland.**

[Español](#español) · [English](#english)

---

## Español

**Taskbar Waybar** es una modificación de [Waybar](https://github.com/Alexays/Waybar), basada en el código fuente de la versión **0.12.0**. Su objetivo es ampliar el módulo `wlr/taskbar` con funciones de agrupación, selección y gestión de ventanas, además de miniaturas de previsualización.

> **Estado del proyecto:** experimental y en desarrollo activo. Todavía no cuenta con paquetes de lanzamiento ni con un instalador automático.

### Funciones

- **Agrupación por aplicación:** las ventanas de una misma aplicación se muestran en una entrada agrupada de la barra de tareas.
- **Selector de ventanas:** permite identificar y seleccionar ventanas individuales dentro de un grupo.
- **Menús contextuales por ventana:** ofrece acciones para gestionar ventanas individuales.
- **Acciones por grupo:** permite ejecutar acciones compatibles sobre un conjunto de ventanas.
- **Miniaturas de ventanas:** muestra capturas de las ventanas pertenecientes a un grupo.
- **Activación desde la previsualización:** permite seleccionar una ventana desde su miniatura; al pasar el cursor sobre una previsualización también puede activarse la ventana correspondiente.

La implementación de las miniaturas utiliza protocolos de Wayland para obtener información de ventanas (*foreign toplevels*) y capturar imágenes. Entre ellos se encuentran `ext-foreign-toplevel-list-v1`, `ext-foreign-toplevel-image-capture-source-v1` y `ext-image-copy-capture-v1`.

### Requisitos y compatibilidad

Taskbar Waybar está diseñado para sesiones **Wayland**. Las miniaturas dependen de que el compositor implemente los protocolos mencionados; por eso, su disponibilidad puede variar según el compositor y su versión.

El desarrollo y las pruebas se han realizado en una sesión de **Wayfire**. Esto no garantiza que todos los compositores basados en wlroots implementen los protocolos necesarios.

Este repositorio contiene el código fuente de Waybar y las modificaciones de Taskbar Waybar. **No incluye ni instala** un compositor, un entorno de escritorio, un lanzador de aplicaciones ni una configuración completa del escritorio.

#### Componentes opcionales

Es posible utilizar un lanzador como [nwg-menu](https://github.com/nwg-piotr/nwg-menu) junto a Waybar, pero **no es un requisito** de la barra de tareas. El compositor y el lanzador son componentes independientes que cada persona puede elegir y configurar por separado.

### Compilar desde el código fuente

Taskbar Waybar utiliza el sistema de compilación Meson, al igual que Waybar original. Antes de compilar, instala las dependencias de desarrollo que requiere Waybar para tu distribución de Linux. Consulta la [documentación del proyecto original](https://github.com/Alexays/Waybar) para revisar la lista de dependencias y las instrucciones específicas de cada distribución.

Desde la carpeta raíz del repositorio, configura y compila el proyecto:

```sh
meson setup build
meson compile -C build
```

Ejecuta el binario compilado con:

```sh
./build/waybar
```

Si ya existe una carpeta `build` de una compilación anterior, revisa su configuración de Meson antes de volver a configurarla. Las opciones de compilación y los módulos opcionales de Waybar pueden depender de las bibliotecas instaladas en el sistema.

### Configuración

Taskbar Waybar conserva el modelo de configuración de Waybar. Para la configuración general y los módulos, consulta la [documentación de configuración de Waybar](https://github.com/Alexays/Waybar/wiki).

Las funciones específicas de la barra de tareas están implementadas en el módulo `wlr/taskbar`. Los ejemplos de configuración y la documentación detallada de las nuevas funciones se ampliarán a medida que avance el proyecto.

### Alcance del proyecto

Este repositorio se concentra en el código de Waybar y en las funciones de su barra de tareas. Los componentes relacionados se mantienen separados:

- **Wayfire:** compositor que puede alojar la sesión Wayland; no está incluido en este repositorio.
- **nwg-menu:** lanzador de aplicaciones opcional; no forma parte de este repositorio.
- **Configuración del escritorio Hermes y paquetes:** trabajo relacionado, pero fuera del alcance de este repositorio.

La distribución inicial se realizará mediante código fuente. En una etapa futura se podrán añadir paquetes Debian e instrucciones de instalación automatizada.

### Créditos y licencia

Taskbar Waybar deriva de [Alexays/Waybar](https://github.com/Alexays/Waybar) y utiliza como punto de partida la versión **0.12.0**. Reconocemos el proyecto original y a sus colaboradores por el código fuente sobre el que se basa este desarrollo.

El proyecto original Waybar se distribuye bajo la **licencia MIT**. Se debe conservar el archivo `LICENSE` original, incluidos sus avisos de copyright y permisos. Consulta [`LICENSE`](LICENSE) para ver el texto de la licencia aplicable.

---

Taskbar Waybar es un desarrollo independiente basado en Waybar; no es un proyecto oficial del equipo de Waybar.

---

## English

**Taskbar Waybar** is a modification of [Waybar](https://github.com/Alexays/Waybar), based on the **0.12.0** source code. Its goal is to extend the `wlr/taskbar` module with window grouping, selection and management features, as well as thumbnail previews.

> **Project status:** Experimental and under active development. Release packages and an automatic installer are not available yet.

### Features

- **Application grouping:** windows belonging to the same application are represented by a grouped taskbar entry.
- **Window selector:** identify and select individual windows within a group.
- **Per-window context menus:** access actions for managing individual windows.
- **Group actions:** perform supported actions on a group of windows.
- **Window thumbnails:** display captured previews of windows belonging to a group.
- **Preview activation:** select a window from its thumbnail; hovering over a preview can also activate the corresponding window.

The thumbnail implementation uses Wayland protocols to obtain foreign toplevel information and capture images. These include `ext-foreign-toplevel-list-v1`, `ext-foreign-toplevel-image-capture-source-v1`, and `ext-image-copy-capture-v1`.

### Requirements and compatibility

Taskbar Waybar is intended for **Wayland** sessions. Window thumbnails depend on compositor support for the protocols listed above, so availability may vary between compositors and their versions.

Development and testing have been carried out in a **Wayfire** session. This does not guarantee that every wlroots-based compositor implements the required protocols.

This repository contains the Waybar source code and the Taskbar Waybar modifications. **It does not include or install** a compositor, desktop environment, application launcher, or complete desktop configuration.

#### Optional components

A launcher such as [nwg-menu](https://github.com/nwg-piotr/nwg-menu) can be used alongside Waybar, but it is **not required** by the taskbar implementation. The compositor and launcher are separate components that users can choose and configure independently.

### Building from source

Taskbar Waybar uses the Meson build system, just like upstream Waybar. Before building, install the development dependencies required by Waybar for your Linux distribution. Refer to the [upstream project documentation](https://github.com/Alexays/Waybar) for the dependency list and distribution-specific instructions.

From the repository root, configure and compile the project:

```sh
meson setup build
meson compile -C build
```

Run the compiled binary with:

```sh
./build/waybar
```

If a `build` directory already exists from a previous build, review its Meson configuration before reconfiguring it. Build options and optional Waybar modules may depend on the libraries installed on your system.

### Configuration

Taskbar Waybar retains Waybar's configuration model. For general setup and module configuration, consult the [Waybar configuration documentation](https://github.com/Alexays/Waybar/wiki).

The taskbar-specific features are implemented in the `wlr/taskbar` module. Configuration examples and detailed documentation for the added features will be expanded as the project develops.

### Project scope

This repository focuses on the Waybar source code and its taskbar functionality. Related components are kept separate:

- **Wayfire:** a compositor that can host the Wayland session; it is not included here.
- **nwg-menu:** an optional application launcher; it is not part of this repository.
- **Hermes desktop configuration and packages:** related work, but outside the scope of this repository.

The initial distribution method is source code. Debian packages and installation automation may be added at a later stage.

### Credits and license

Taskbar Waybar is derived from [Alexays/Waybar](https://github.com/Alexays/Waybar), starting from upstream version **0.12.0**. The original project and its contributors are acknowledged for the source code on which this development is based.

The upstream Waybar project is distributed under the **MIT License**. The original `LICENSE` file, including its copyright and permission notices, must be retained. See [`LICENSE`](LICENSE) for the applicable license text.

---

Taskbar Waybar is an independent development based on Waybar; it is not an official upstream Waybar project.
