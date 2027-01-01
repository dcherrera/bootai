/*
 * bad_relocs.c — one relocation efi/reloc.c would not apply, per variant (check_relocs_red.sh)
 *
 *   BAD_SYM   a data pointer to an undefined symbol: R_X86_64_64 against a symbol
 *   BAD_TEXT  an absolute address in .text: a RELATIVE entry outside writable data (TEXTREL)
 *   BAD_CALL  a call to an undefined function: a PLT relocation
 */

#if defined(BAD_SYM)
extern char ba_no_such_symbol[];
void *ba_bad_ptr = ba_no_such_symbol;
#elif defined(BAD_TEXT)
__asm__(".pushsection .text\nba_bad_text:\n.quad ba_bad_text\n.popsection\n");
#elif defined(BAD_CALL)
void ba_no_such_function(void);
void ba_bad_call(void) { ba_no_such_function(); }
#else
#error "pick a variant"
#endif
