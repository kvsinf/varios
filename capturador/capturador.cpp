#include <libxml/parser.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>
#include <stdexcept>
#include <memory>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>
#include <unordered_map>
#include <set>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <cstdio>

namespace fs = std::filesystem;

std::string limpiar(const std::string& texto)
{
    const auto inicio = texto.find_first_not_of(" \t\r\n");
    if (inicio == std::string::npos)
        return {};
    return texto.substr(inicio, texto.find_last_not_of(" \t\r\n") - inicio + 1);
}

struct Carpetas { fs::path entrada, salida; };

Carpetas leer_configuracion(const fs::path& archivo)
{
    std::ifstream config(archivo);
    if (!config)
        throw std::runtime_error("No se pudo abrir " + archivo.string());

    std::string linea;
    Carpetas carpetas;
    while (std::getline(config, linea))
    {
        linea = limpiar(linea);
        if (linea.empty() || linea.front() == '#')
            continue;
        const auto pos = linea.find('=');
        if (pos == std::string::npos)
            continue;
        if (limpiar(linea.substr(0, pos)) == "carpeta_entrada")
            carpetas.entrada = limpiar(linea.substr(pos + 1));
        else if (limpiar(linea.substr(0, pos)) == "carpeta_salida")
            carpetas.salida = limpiar(linea.substr(pos + 1));
    }
    for (auto* ruta : {&carpetas.entrada, &carpetas.salida})
    {
        if (ruta->empty())
            throw std::runtime_error("Falta carpeta_entrada o carpeta_salida");
        if (ruta->is_relative())
            *ruta = archivo.parent_path() / *ruta;
        *ruta = fs::weakly_canonical(*ruta);
    }
    if (!fs::is_directory(carpetas.entrada))
        throw std::runtime_error("Carpeta de entrada inexistente");
    if (carpetas.entrada == carpetas.salida)
        throw std::runtime_error("Entrada y salida no pueden ser iguales");
    fs::create_directories(carpetas.salida);
    if (fs::equivalent(carpetas.entrada, carpetas.salida))
        throw std::runtime_error("Entrada y salida no pueden ser iguales");
    return carpetas;
}

bool extension_xml(const fs::path& archivo)
{
    auto extension = archivo.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return extension == ".xml";
}

using Documento = std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)>;

Documento validar_xml(const fs::path& archivo, std::string& error)
{
    std::unique_ptr<xmlParserCtxt, decltype(&xmlFreeParserCtxt)> contexto(
        xmlNewParserCtxt(), xmlFreeParserCtxt);
    if (!contexto)
        throw std::runtime_error("No se pudo crear el analizador XML");

    std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> documento(
        xmlCtxtReadFile(contexto.get(), archivo.c_str(), nullptr,
                        XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING),
        xmlFreeDoc);

    if (!documento || !contexto->wellFormed || !xmlDocGetRootElement(documento.get()))
    {
        const auto* detalle = xmlCtxtGetLastError(contexto.get());
        error = detalle && detalle->message ? limpiar(detalle->message) : "XML invalido o ilegible";
        return Documento(nullptr, xmlFreeDoc);
    }
    // No se admiten DTD en los documentos de entrada.
    if (documento->intSubset || documento->extSubset)
    {
        error = "DTD no permitido";
        return Documento(nullptr, xmlFreeDoc);
    }
    return documento;
}

using Expresion = std::unique_ptr<xmlXPathCompExpr, decltype(&xmlXPathFreeCompExpr)>;
struct Regla
{
    std::string nombre;
    Expresion xpath;
    std::string valor_fijo;
    std::vector<std::string> destino;
    std::vector<Regla> hijos;
    bool grupo = false;
};

// Convierte rutas simples a XPath independiente del prefijo XML.
std::string convertir_ruta_xpath(const std::string& ruta)
{
    if (ruta.empty())
        throw std::runtime_error("Ruta XML vacia");
    // Las expresiones XPath explicitas se conservan.
    if (ruta.front() == '/' || ruta.front() == '.' || ruta.front() == '(' ||
        ruta.find_first_of("[(@*") != std::string::npos)
        return ruta;

    std::string xpath = "/";
    std::size_t inicio = 0;
    while (true)
    {
        const auto fin = ruta.find('/', inicio);
        const auto nombre = ruta.substr(inicio, fin - inicio);
        if (nombre.empty() || xmlValidateNCName(BAD_CAST nombre.c_str(), 0) != 0)
            throw std::runtime_error("Ruta XML invalida: " + ruta);
        xpath += "/*[local-name()='" + nombre + "']";
        if (fin == std::string::npos)
            break;
        inicio = fin + 1;
    }
    return xpath;
}

std::vector<std::string> preparar_destino(const std::string& ruta)
{
    std::vector<std::string> partes;
    std::size_t inicio = 0;
    while (true)
    {
        auto fin = ruta.find('/', inicio);
        auto nombre = ruta.substr(inicio, fin - inicio);
        if (nombre.empty() || xmlValidateNCName(BAD_CAST nombre.c_str(), 0) != 0)
            throw std::runtime_error("Destino invalido: " + ruta);
        partes.push_back(nombre);
        if (fin == std::string::npos) break;
        inicio = fin + 1;
    }
    if (partes.front() == "Documento") partes.erase(partes.begin());
    if (partes.empty()) throw std::runtime_error("Destino sin nodo: " + ruta);
    return partes;
}

// Dentro de un grupo, las rutas simples se evalúan desde su nodo actual.
std::string ruta_relativa(std::string ruta, const std::string& origen)
{
    if (ruta == ".") return ruta;
    if (ruta.empty()) throw std::runtime_error("Ruta relativa vacia");
    if (ruta.front() == '/' || ruta.front() == '.' || ruta.front() == '(' ||
        ruta.find_first_of("[(@*") != std::string::npos)
        return ruta;
    if (ruta == origen) return ".";
    if (ruta.starts_with(origen + "/")) ruta.erase(0, origen.size()+1);
    return "." + convertir_ruta_xpath(ruta).substr(1);
}

std::vector<Regla> leer_bloque(const std::vector<std::string>& lineas,
                             std::size_t& i, bool interno,
                             const std::vector<std::string>& prefijo = {},
                             const std::string& origen = {})
{
    std::vector<Regla> reglas;
    while (i < lineas.size())
    {
        auto linea = lineas[i++];
        if (linea == "[FIN_REPETIR]")
        {
            if (!interno || reglas.empty()) throw std::runtime_error("Cierre de grupo invalido o vacio");
            return reglas;
        }
        bool grupo = linea == "[REPETIR]";
        if (grupo)
        {
            if (i == lineas.size()) throw std::runtime_error("Falta definicion de grupo");
            linea = lineas[i++];
        }
        auto pos = linea.find('=');
        if (pos == std::string::npos) throw std::runtime_error("Regla sin separador =: " + linea);
        auto nombre = limpiar(linea.substr(0,pos));
        auto texto = limpiar(linea.substr(pos+1));
        auto destino = preparar_destino(nombre);
        auto completo = destino;
        if (interno)
        {
            if (destino.size() <= prefijo.size() || !std::equal(prefijo.begin(),prefijo.end(),destino.begin()))
                throw std::runtime_error("Destino fuera del grupo: " + nombre);
            destino.erase(destino.begin(),destino.begin()+prefijo.size());
        }
        for (const auto& anterior : reglas)
        {
            auto n = std::min(destino.size(), anterior.destino.size());
            if (std::equal(destino.begin(), destino.begin()+n, anterior.destino.begin()))
                throw std::runtime_error("Destinos duplicados o incompatibles: " + nombre);
        }
        Regla regla{nombre, Expresion(nullptr, xmlXPathFreeCompExpr), {}, std::move(destino), {}, grupo};
        if (!grupo && texto.starts_with("FIJO:")) regla.valor_fijo = limpiar(texto.substr(5));
        else
        {
            if (grupo && texto.starts_with("FIJO:")) throw std::runtime_error("Grupo no admite FIJO");
            auto expresion = interno ? ruta_relativa(texto, origen) : convertir_ruta_xpath(texto);
            regla.xpath.reset(xmlXPathCompile(BAD_CAST expresion.c_str()));
            if (!regla.xpath) throw std::runtime_error("XPath invalido: " + linea);
        }
        if (grupo)
        {
            auto ultimo = texto.substr(texto.find_last_of('/') == std::string::npos ? 0 : texto.find_last_of('/')+1);
            regla.hijos = leer_bloque(lineas, i, true, completo, ultimo);
        }
        reglas.push_back(std::move(regla));
    }
    if (interno) throw std::runtime_error("Falta [FIN_REPETIR]");
    if (reglas.empty()) throw std::runtime_error("Configuracion de elementos vacia");
    return reglas;
}

std::vector<Regla> leer_elementos(const fs::path& archivo)
{
    std::ifstream entrada(archivo);
    if (!entrada) throw std::runtime_error("No se pudo abrir " + archivo.string());
    std::vector<std::string> lineas;
    std::string linea;
    while (std::getline(entrada,linea))
    {
        if (lineas.empty() && linea.starts_with("\xEF\xBB\xBF")) linea.erase(0,3);
        linea = limpiar(linea);
        if (!linea.empty() && linea.front() != '#') lineas.push_back(linea);
    }
    std::size_t i = 0;
    return leer_bloque(lineas,i,false);
}

struct RutaIdentificacion
{
    Expresion xpath;
    std::unordered_map<std::string, std::set<std::string>> valores;
};

struct Configuraciones
{
    std::unordered_map<std::string, std::vector<Regla>> elementos;
    std::unordered_map<std::string, RutaIdentificacion> rutas;
    std::size_t cantidad = 0;
};

Configuraciones cargar_identificacion(const fs::path& carpeta)
{
    std::ifstream entrada(carpeta / "identificacion.txt");
    if (!entrada)
        throw std::runtime_error("No se pudo abrir identificacion.txt");

    Configuraciones config;
    std::string linea;
    std::size_t numero = 0;
    while (std::getline(entrada, linea))
    {
        ++numero;
        if (numero == 1 && linea.starts_with("\xEF\xBB\xBF"))
            linea.erase(0, 3);
        linea = limpiar(linea);
        if (linea.empty() || linea.front() == '#')
            continue;
        const auto primero = linea.find('|');
        const auto ultimo = linea.rfind('|');
        if (primero == std::string::npos || primero == ultimo)
            throw std::runtime_error("identificacion.txt: linea invalida " + std::to_string(numero));
        const auto nombre = limpiar(linea.substr(0, primero));
        const auto ruta = limpiar(linea.substr(primero + 1, ultimo - primero - 1));
        const auto valor = limpiar(linea.substr(ultimo + 1));
        if (nombre.empty() || fs::path(nombre).filename() != fs::path(nombre) ||
            fs::path(nombre).extension() != ".txt" || nombre == "identificacion.txt" || valor.empty())
            throw std::runtime_error("identificacion.txt: configuracion o valor invalido en linea " + std::to_string(numero));
        const auto expresion = convertir_ruta_xpath(ruta);
        auto it = config.rutas.find(expresion);
        if (it == config.rutas.end())
        {
            Expresion xpath(xmlXPathCompile(BAD_CAST expresion.c_str()), xmlXPathFreeCompExpr);
            if (!xpath)
                throw std::runtime_error("XPath de identificacion invalido: " + ruta);
            it = config.rutas.emplace(expresion, RutaIdentificacion{std::move(xpath), {}}).first;
        }
        if (!config.elementos.contains(nombre))
            config.elementos.emplace(nombre, leer_elementos(carpeta / nombre));
        if (it->second.valores[valor].insert(nombre).second)
            ++config.cantidad;
    }
    if (!config.cantidad)
        throw std::runtime_error("identificacion.txt sin reglas");
    return config;
}

std::string identificar(xmlDoc* documento, const Configuraciones& config, std::string& error)
{
    std::unique_ptr<xmlXPathContext, decltype(&xmlXPathFreeContext)> contexto(
        xmlXPathNewContext(documento), xmlXPathFreeContext);
    if (!contexto)
        throw std::runtime_error("No se pudo crear contexto XPath");
    std::set<std::string> coincidencias;
    for (const auto& [ruta, regla] : config.rutas)
    {
        std::unique_ptr<xmlXPathObject, decltype(&xmlXPathFreeObject)> resultado(
            xmlXPathCompiledEval(regla.xpath.get(), contexto.get()), xmlXPathFreeObject);
        if (!resultado || resultado->type != XPATH_NODESET)
        {
            error = "XPath de identificacion no devuelve nodos: " + ruta;
            return {};
        }
        const auto* nodos = resultado->nodesetval;
        if (!nodos || nodos->nodeNr == 0)
            continue;
        if (nodos->nodeNr != 1)
        {
            error = "Ruta de identificacion con multiples nodos: " + ruta;
            return {};
        }
        xmlChar* contenido = xmlNodeGetContent(nodos->nodeTab[0]);
        const auto valor = limpiar(contenido ? reinterpret_cast<const char*>(contenido) : "");
        xmlFree(contenido);
        const auto it = regla.valores.find(valor);
        if (it != regla.valores.end())
            coincidencias.insert(it->second.begin(), it->second.end());
    }
    if (coincidencias.empty())
        error = "Documento sin identificacion";
    else if (coincidencias.size() > 1)
    {
        error = "Identificacion ambigua:";
        for (const auto& nombre : coincidencias)
            error += " " + nombre;
    }
    else
        return *coincidencias.begin();
    return {};
}

void agregar_valor(xmlNode* raiz, const Regla& regla, const std::string& valor)
{
    if (!xmlCheckUTF8(BAD_CAST valor.c_str()) || valor.find('\0') != std::string::npos)
        throw std::runtime_error("Valor no es UTF-8 valido: " + regla.nombre);
    for (unsigned char c : valor)
        if (c < 32 && c != 9 && c != 10 && c != 13)
            throw std::runtime_error("Caracter XML invalido: " + regla.nombre);
    auto* padre = raiz;
    for (std::size_t i = 0; i + 1 < regla.destino.size(); ++i)
    {
        const auto* nombre = BAD_CAST regla.destino[i].c_str();
        auto* hijo = padre->children;
        while (hijo && (hijo->type != XML_ELEMENT_NODE || !xmlStrEqual(hijo->name, nombre)))
            hijo = hijo->next;
        if (!hijo) hijo = xmlNewChild(padre, nullptr, nombre, nullptr);
        if (!hijo) throw std::runtime_error("No se pudo crear nodo padre");
        padre = hijo;
    }
    if (!xmlNewTextChild(padre, nullptr, BAD_CAST regla.destino.back().c_str(), BAD_CAST valor.c_str()))
        throw std::runtime_error("No se pudo crear nodo destino");
}

void guardar_xml(xmlDoc* doc, const fs::path& archivo)
{
    xmlChar* bytes = nullptr;
    int longitud = 0;
    xmlDocDumpFormatMemoryEnc(doc, &bytes, &longitud, "UTF-8", 1);
    struct Liberar { void operator()(xmlChar* p) const { xmlFree(p); } };
    std::unique_ptr<xmlChar, Liberar> memoria(bytes);
    if (!bytes || longitud <= 0) throw std::runtime_error("No se pudo serializar XML");
    // Escribir directamente el XML serializado en RAM, sin temporales.
    int fd = open(archivo.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        throw std::runtime_error("No se pudo abrir salida: " + std::string(std::strerror(errno)));
    std::size_t escritos = 0;
    bool ok = true;
    while (escritos < static_cast<std::size_t>(longitud))
    {
        auto n = write(fd, bytes + escritos, longitud - escritos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = false; break; }
        escritos += n;
    }
    if (close(fd) != 0) ok = false;
    if (!ok)
        throw std::runtime_error("Error al escribir XML de salida; archivo posiblemente incompleto");
}

bool leer_bloque_xml(xmlXPathContext* contexto, xmlNode* origen, const std::vector<Regla>& reglas, xmlNode* raiz)
{
    bool lectura_ok = true;
    for (const auto& regla : reglas)
    {
        contexto->node = origen;
        // Los valores fijos ya estan en RAM; no requieren XPath.
        if (!regla.xpath)
        {
            agregar_valor(raiz, regla, regla.valor_fijo);
            std::cout << regla.destino.back() << ": " << regla.valor_fijo << '\n';
            continue;
        }
        std::unique_ptr<xmlXPathObject, decltype(&xmlXPathFreeObject)> resultado(
            xmlXPathCompiledEval(regla.xpath.get(), contexto), xmlXPathFreeObject);
        if (!resultado || resultado->type != XPATH_NODESET)
        {
            std::cout << "[ERROR] " << regla.destino.back() << ": XPath no devuelve nodos\n";
            lectura_ok = false;
            continue;
        }
        auto* nodos = resultado->nodesetval;
        if (!nodos || nodos->nodeNr == 0)
        {
            // La obligatoriedad se comprueba posteriormente en el validador.
            std::cout << regla.destino.back() << ": Omitido\n";
            continue;
        }
        if (regla.grupo)
        {
            auto* padre = raiz;
            for (std::size_t j=0; j+1<regla.destino.size(); ++j)
            {
                auto nombre = BAD_CAST regla.destino[j].c_str();
                auto* hijo = padre->children;
                while (hijo && (hijo->type != XML_ELEMENT_NODE || !xmlStrEqual(hijo->name,nombre))) hijo=hijo->next;
                if (!hijo) hijo=xmlNewChild(padre,nullptr,nombre,nullptr);
                if (!hijo) throw std::runtime_error("No se pudo crear padre del grupo");
                padre=hijo;
            }
            xmlXPathNodeSetSort(nodos);
            for (int j=0; j<nodos->nodeNr; ++j)
            {
                auto* nodo=nodos->nodeTab[j];
                if (nodo->type != XML_ELEMENT_NODE)
                {
                    std::cout << "[ERROR] Grupo no devuelve elementos XML\n";
                    lectura_ok=false;
                    continue;
                }
                auto* nuevo=xmlNewChild(padre,nullptr,BAD_CAST regla.destino.back().c_str(),nullptr);
                if (!nuevo) throw std::runtime_error("No se pudo crear grupo");
                std::cout << "[" << regla.destino.back() << " " << j+1 << "]\n";
                if (!leer_bloque_xml(contexto,nodo,regla.hijos,nuevo)) lectura_ok=false;
            }
            continue;
        }
        if (nodos->nodeNr != 1)
        {
            std::cout << "[ERROR] " << regla.destino.back() << ": Multiples coincidencias (" << nodos->nodeNr << ")\n";
            lectura_ok = false;
            continue;
        }
        xmlChar* valor = xmlNodeGetContent(nodos->nodeTab[0]);
        std::string texto = valor ? reinterpret_cast<const char*>(valor) : "";
        xmlFree(valor);
        agregar_valor(raiz, regla, limpiar(texto));
        std::cout << regla.destino.back() << ": " << limpiar(texto) << '\n';
    }
    return lectura_ok;
}

bool leer_nodos(xmlDoc* documento, const std::vector<Regla>& reglas, xmlNode* raiz)
{
    std::unique_ptr<xmlXPathContext, decltype(&xmlXPathFreeContext)> contexto(
        xmlXPathNewContext(documento), xmlXPathFreeContext);
    if (!contexto) throw std::runtime_error("No se pudo crear contexto XPath");
    return leer_bloque_xml(contexto.get(), xmlDocGetRootElement(documento), reglas, raiz);
}

void leer_carpeta(const fs::path& carpeta, const fs::path& salida, const Configuraciones& config)
{
    if (!fs::is_directory(carpeta))
        throw std::runtime_error("La carpeta de entrada no existe o no es un directorio");

    std::vector<fs::path> archivos;
    for (const auto& entrada : fs::directory_iterator(carpeta))
    {
        if (fs::is_regular_file(entrada.symlink_status()) && extension_xml(entrada.path()))
            archivos.push_back(entrada.path());
    }
    std::sort(archivos.begin(), archivos.end());
    std::size_t validos = 0;
    std::size_t leidos = 0;
    std::size_t identificados = 0;
    std::size_t guardados = 0;
    for (const auto& archivo : archivos)
    {
        std::string error;
        if (auto documento = validar_xml(archivo, error))
        {
            ++validos;
            std::cout << "[OK] " << archivo.filename().string() << " - XML valido\n";
            const auto nombre = identificar(documento.get(), config, error);
            if (nombre.empty())
            {
                std::cout << "[ERROR IDENTIFICACION] " << error << '\n';
                continue;
            }
            ++identificados;
            std::cout << "[IDENTIFICADO] " << nombre << '\n';
            try
            {
                Documento nuevo(xmlNewDoc(BAD_CAST "1.0"), xmlFreeDoc);
                if (!nuevo) throw std::runtime_error("No se pudo crear XML");
                auto* raiz = xmlNewNode(nullptr, BAD_CAST "Documento");
                if (!raiz) throw std::runtime_error("No se pudo crear raiz");
                xmlDocSetRootElement(nuevo.get(), raiz);
                if (leer_nodos(documento.get(), config.elementos.at(nombre), raiz))
                {
                    ++leidos;
                    guardar_xml(nuevo.get(), salida / archivo.filename());
                    ++guardados;
                    std::cout << "[GUARDADO] " << (salida / archivo.filename()).string() << '\n';
                }
            }
            catch (const std::exception& e)
            {
                std::cout << "[ERROR PROCESAMIENTO] " << e.what() << '\n';
            }
        }
        else
        {
            std::cout << "[ERROR] " << archivo.filename().string() << " - " << error << '\n';
        }
    }
    std::cout << "[TOTAL] " << archivos.size() << " archivos con extension XML\n"
              << "[VALIDOS] " << validos << '\n'
              << "[RECHAZADOS] " << archivos.size() - validos << '\n'
              << "[IDENTIFICADOS] " << identificados << '\n'
              << "[ERRORES IDENTIFICACION] " << validos - identificados << '\n'
              << "[LECTURAS OK] " << leidos << '\n'
              << "[ERRORES LECTURA] " << identificados - leidos << '\n'
              << "[GUARDADOS] " << guardados << '\n'
              << "[ERRORES SALIDA] " << leidos - guardados << '\n';
}

int main()
{
    try
    {
        const auto base = fs::canonical("/proc/self/exe").parent_path();
        const auto carpeta = leer_configuracion(base / "capturador.conf");
        std::cout << "[CONFIG] Configuracion cargada\n";
        std::cout << "[ENTRADA] " << carpeta.entrada.string() << '\n';
        std::cout << "[SALIDA] " << carpeta.salida.string() << '\n';
        const auto config = cargar_identificacion(base / "config");
        std::cout << "[CONFIG] " << config.elementos.size() << " configuraciones cargadas en RAM\n"
                  << "[CONFIG] " << config.cantidad << " reglas de identificacion, "
                  << config.rutas.size() << " XPath distintos\n";
        leer_carpeta(carpeta.entrada, carpeta.salida, config);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "[ERROR] " << error.what() << '\n';
        return 1;
    }
}
