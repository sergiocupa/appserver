//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  gw_path: caminhos e sistema de arquivos, Windows + Linux. O gateway montava caminhos
//  com '\\' literal e o controlador apagava pasta chamando o shell ("rmdir /s /q"), o que
//  prendia a thread, nao reportava erro e nao existia fora do Windows.
//
//  Convencao: TODO caminho montado aqui usa '/' como separador. O Windows aceita '/' em
//  todas as APIs de arquivo, entao um separador so serve as duas plataformas.

#pragma once
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>

#define GW_PATH_SEP '/'

// Concatena 'base' + '/' + 'leaf' em out (sempre termina em '\0'). Retorna out.
char* gw_path_join(char* out, size_t size, const char* base, const char* leaf);

// Troca '\\' por '/' no lugar (para caminhos vindos de fora).
void  gw_path_normalize(char* path);

// Cria o diretorio e todos os pais que faltarem. 1 = existe ao final; 0 = falhou.
int   gw_mkdir_p(const char* path);

// Remove recursivamente arquivo ou diretorio. 1 = nao existe mais ao final (inclui o
// caso "ja nao existia"); 0 = alguma remocao falhou (arquivo em uso, permissao).
int   gw_rmtree(const char* path);

int   gw_file_exists(const char* path);
int   gw_dir_exists(const char* path);

// Enumera as entradas diretas de 'dir' (sem "." e ".."), chamando cb para cada uma.
// 'is_dir' diz se a entrada e um diretorio. Retorna a quantidade visitada, ou -1 se
// 'dir' nao pode ser aberto. cb pode ser NULL (so conta).
typedef void (*GwDirEntryFn)(void* user, const char* name, int is_dir);
int   gw_dir_list(const char* dir, GwDirEntryFn cb, void* user);

// ---- arquivo grande (>2GB) -------------------------------------------------
// fseek/ftell usam long, que no Windows e' 32 bits: um .webm/.mp4 de 3GB estoura
// silenciosamente. Estes tres embrulham a variante 64-bit de cada plataforma.
FILE* gw_fopen_rb(const char* path);
int   gw_fseek64(FILE* f, int64_t off, int origin);
int64_t gw_ftell64(FILE* f);
// Marca o arquivo (aberto para escrita) como esparso: um trecho pulado com seek nao ocupa disco.
// No Linux os sistemas de arquivo comuns ja fazem isso; no NTFS precisa pedir. 1 = ok.
int   gw_file_is_sparse(FILE* f);
// Cuts the file (open for writing) at the current position. 1 = ok.
int   gw_file_cut_here(FILE* f);

// ---- gravacao conferida (RELEASE.html, item 2.1.4) -------------------------
// Toda a saida do gateway (segmentos, init, manifestos, arquivo unico) passa por aqui. Antes o
// retorno do fwrite nao era olhado em lugar nenhum: com o disco cheio os segmentos saiam
// cortados e o manifesto era publicado como se estivesse tudo certo. Agora uma gravacao que
// falha fica marcada no arquivo, e gw_fclose devolve erro -- e assim que a falha chega a quem
// decide publicar o manifesto.
int   gw_fwrite(const void* p, size_t n, FILE* f);        // 1 = gravou tudo; 0 = falhou
int   gw_fprintf(FILE* f, const char* fmt, ...);          // idem, para texto
int   gw_fclose(FILE* f);                                  // 0 = ok; -1 = alguma gravacao (ou o fechamento) falhou
// So para teste: depois de 'bytes' gravados a partir de agora (somando todos os arquivos),
// toda gravacao falha, como num disco que encheu. -1 desliga.
void  gw_write_failure_after(long long bytes);
// So para teste: se a cota ja cortou alguma gravacao desde o ultimo gw_write_failure_after, e
// o total de bytes que ja passaram por gw_fwrite (para o teste saber quanto um preparo grava).
int       gw_write_failure_happened(void);
long long gw_bytes_written(void);
