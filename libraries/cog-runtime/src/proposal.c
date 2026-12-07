#define _POSIX_C_SOURCE 200809L
#include "proposal_internal.h"
#include "runtime_prefix.h"
#include "yyjson.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/rand.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>

static const char alphabet[] = "0123456789abcdef";
static const char held_prefix[] = ".publishing-";
typedef struct proposal {
    const char *id,*kind,*target,*after,*before,*base,*scope,*session,*binding;
    bool held;
    char token[65];
    yyjson_doc *document;
} proposal_t;

static bool is_hex(const char *s, size_t n)
{ return s && strlen(s) == n && strspn(s,alphabet) == n; }

static const char *field(yyjson_val *obj, const char *key)
{
    yyjson_val *v = yyjson_obj_get(obj,key);
    const char *s = yyjson_get_str(v);
    return s && strlen(s) == yyjson_get_len(v) ? s : NULL;
}
static cog_result_t read_proposal(int directory, const char *name, proposal_t *p)
{
    p->held = !strncmp(name,held_prefix,sizeof(held_prefix)-1U);
    const char *id = p->held ? name + sizeof(held_prefix)-1U : name;
    char *bytes = NULL;
    size_t length;
    cog_result_t rc = proposal_read_file(directory,name,PROPOSAL_RECORD_MAX,true,&bytes,&length,NULL);
    if (rc == COG_OK) rc = proposal_digest(bytes,length,p->token);
    if (rc == COG_OK) {
        p->document = yyjson_read(bytes,length,0);
        yyjson_val *v = yyjson_doc_get_root(p->document);
        p->kind=field(v,"kind"); p->id=field(v,"id"); p->scope=field(v,"scope"); p->session=field(v,"session");
        p->target=field(v,"target"); p->after=field(v,"after"); p->base=field(v,"base"); p->before=field(v,"before");
        p->binding=field(v,"binding");
        if (!p->binding || yyjson_get_uint(yyjson_obj_get(v,"version")) != 1 || !p->kind || !p->id || strcmp(p->id,id) ||
            !p->scope || !p->session || !p->target || !p->after || !p->base ||
            (!p->before && !yyjson_is_null(yyjson_obj_get(v,"before")))) rc=COG_ERROR_PROTOCOL;
    }
    free(bytes);
    return rc;
}
static bool same_scope(const proposal_t *p, const cog_proposal_scope_t *scope, const proposal_scope_files_t *f)
{ return !strcmp(p->scope,f->identity) && !strcmp(p->session,scope->session_id); }

static bool summary(yyjson_mut_doc *doc, yyjson_mut_val *v, const proposal_t *p)
{
    return yyjson_mut_obj_add_strcpy(doc,v,"id",p->id) && yyjson_mut_obj_add_strcpy(doc,v,"kind",p->kind) &&
        yyjson_mut_obj_add_strcpy(doc,v,"target",p->target) &&
        (!p->held || yyjson_mut_obj_add_str(doc,v,"state","indeterminate"));
}
static bool nullable(yyjson_mut_doc *doc, yyjson_mut_val *v, const char *key, const char *value)
{ return value ? yyjson_mut_obj_add_strcpy(doc,v,key,value) : yyjson_mut_obj_add_null(doc,v,key); }

static cog_result_t save_proposal(int dir, const proposal_t *p)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *v = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc,v);
    bool ok = v && summary(doc,v,p) && yyjson_mut_obj_add_uint(doc,v,"version",1) &&
        yyjson_mut_obj_add_str(doc,v,"scope",p->scope) && yyjson_mut_obj_add_str(doc,v,"session",p->session) &&
        nullable(doc,v,"before",p->before) && yyjson_mut_obj_add_str(doc,v,"after",p->after) &&
        yyjson_mut_obj_add_str(doc,v,"base",p->base) && yyjson_mut_obj_add_str(doc,v,"binding",p->binding);
    size_t n;
    char *json = ok ? yyjson_mut_write(doc,0,&n) : NULL;
    cog_result_t rc = json ? proposal_write_file(dir,p->id,json,n,false) : COG_ERROR_NOMEM;
    free(json); yyjson_mut_doc_free(doc);
    return rc;
}
static cog_result_t scan(const cog_proposal_scope_t *scope, const proposal_scope_files_t *f,
    yyjson_mut_doc *doc, yyjson_mut_val *array, size_t *total)
{
    int fd = openat(f->private_dir,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if (fd < 0) return COG_ERROR_IO;
    DIR *d = fdopendir(fd);
    if (!d) {close(fd); return COG_ERROR_IO;}
    cog_result_t rc=COG_OK;
    *total=0;
    for (;;) {
        errno=0;
        struct dirent *e=readdir(d);
        if (!e) {if(errno) rc=COG_ERROR_IO; break;}
        const char *id=e->d_name;
        if (!strncmp(id,held_prefix,sizeof(held_prefix)-1U)) id+=sizeof(held_prefix)-1U;
        if (!is_hex(id,32)) continue;
        if (++*total > PROPOSAL_PENDING_MAX) {rc=COG_ERROR_LIMIT; break;}
        if (!array) continue;
        proposal_t p={0};
        rc=read_proposal(fd,e->d_name,&p);
        if (rc==COG_OK && same_scope(&p,scope,f)) {
            yyjson_mut_val *v=yyjson_mut_obj(doc);
            if (!v || !summary(doc,v,&p) || !yyjson_mut_arr_append(array,v)) rc=COG_ERROR_NOMEM;
        }
        yyjson_doc_free(p.document);
        if (rc != COG_OK) break;
    }
    closedir(d);
    return rc;
}

/* The operator's registration owns the role locator. An unregistered role
 * stages a canonical document without changing profile membership. */
static cog_result_t source_binding(const proposal_t *p, cog_settings_t *editor, char binding[128], bool *flat)
{
    *flat=false;
    if (!proposal_name_valid(p->target)) return COG_ERROR_INVALID_ARG;
    if (!strcmp(p->kind,"skill")) {
        snprintf(binding,128,"workspace:.agents/skills/%s/SKILL.md",p->target);
        return COG_OK;
    }
    if (strcmp(p->kind,"role") || !editor) return COG_ERROR_INVALID_ARG;
    char key[96], standard[96], short_name[80];
    snprintf(key,sizeof(key),"agents.%s.instructions",p->target);
    snprintf(standard,sizeof(standard),"agents/%s.md",p->target);
    snprintf(short_name,sizeof(short_name),"%s.md",p->target);
    const char *registered=NULL;
    cog_result_t rc=cog_settings_get(editor,key,&registered);
    if (rc==COG_ERROR_NOT_FOUND) {
        snprintf(binding,128,"unregistered:%s",standard);
        return COG_OK;
    }
    if (rc!=COG_OK) return rc;
    if (!strcmp(registered,short_name)) *flat=true;
    else if (strcmp(registered,standard)) return COG_ERROR_DENIED;
    snprintf(binding,128,"registered:%s",registered);
    return COG_OK;
}
static cog_result_t read_base(const proposal_scope_files_t *f, const proposal_t *p, cog_settings_t *editor,
    proposal_base_t *base)
{
    strcpy(base->identity,"missing");
    if (!strcmp(p->kind,"setting")) {
        if (!cog_proposal_setting_allowed(p->target)) return COG_ERROR_DENIED;
        char *bytes=NULL; size_t n;
        cog_result_t rc=proposal_read_file(f->settings,"settings.json",16U*1024U*1024U,false,&bytes,&n,base->identity);
        if (rc==COG_ERROR_NOT_FOUND) rc=proposal_read_file(f->settings,"settings.conf",16U*1024U*1024U,false,&bytes,&n,base->identity);
        free(bytes);
        if (rc!=COG_OK && rc!=COG_ERROR_NOT_FOUND) return rc;
        const char *value=NULL;
        rc=cog_settings_get(editor,p->target,&value);
        if (rc==COG_ERROR_NOT_FOUND) return COG_OK;
        if (rc==COG_OK && !(base->before=strdup(value))) rc=COG_ERROR_NOMEM;
        return rc;
    }
    int parent=-1;
    char leaf[96]; size_t n;
    bool flat;
    cog_result_t rc=source_binding(p,editor,base->binding,&flat);
    if (rc!=COG_OK) return rc;
    rc=proposal_source_parent(f,p->kind,p->target,flat,false,&parent,leaf);
    if (rc==COG_OK) rc=proposal_read_file(parent,leaf,PROPOSAL_SOURCE_MAX,false,&base->before,&n,base->identity);
    if (parent>=0) close(parent);
    return rc==COG_ERROR_NOT_FOUND ? COG_OK : rc;
}
typedef struct candidate_diff { const char *target; size_t count; } candidate_diff_t;
static cog_result_t check_diff(void *opaque, const char *path, const char *value)
{
    candidate_diff_t *diff=opaque;
    if (!strcmp(path,diff->target) && value) { ++diff->count; return COG_OK; }
    /* The v1 editor materializes an empty object for a new model offering. */
    size_t n=strlen(path);
    if (value && !strcmp(value,"{}") && !strncmp(diff->target,path,n) && diff->target[n]=='.') return COG_OK;
    return COG_ERROR_DENIED;
}
static cog_result_t prepare(const proposal_t *p,cog_settings_t *editor)
{
    if (strcmp(p->kind,"setting")) return proposal_validate_source(p->kind,p->target,p->after);
    if (!cog_proposal_setting_allowed(p->target)) return COG_ERROR_DENIED;
    if (strlen(p->after)>=COG_SETTINGS_VALUE_CAPACITY) return COG_ERROR_LIMIT;
    cog_result_t rc=cog_settings_set(editor,p->target,p->after);
    if (rc==COG_OK) rc=cog_settings_validate(editor);
    candidate_diff_t diff={p->target,0};
    if (rc==COG_OK) rc=cog_settings_changes(editor,check_diff,&diff);
    if (rc==COG_OK && diff.count!=1U) rc=COG_ERROR_INVALID_ARG;
    return rc;
}
static cog_result_t open_editor(const proposal_scope_files_t *f,const char *id,bool staging,cog_settings_t **out)
{
    char editor[48];
    snprintf(editor,sizeof(editor),"proposal-%s",id);
    cog_result_t rc=staging ? cog_settings_try_open(out,f->settings_path,editor) :
        cog_settings_open(out,f->settings_path,editor);
    /* Recover a private uncommitted validation draft after an interrupted call. */
    if (rc==COG_OK) rc=cog_settings_revert(*out);
    return rc;
}
cog_result_t cog_proposal_stage(const cog_proposal_scope_t *scope,const char *kind,
    const char *target,const char *value,char id[33])
{
    if (!kind || !target || !value || !id) return COG_ERROR_NULL_PTR;
    id[0]=0;
    if (strcmp(kind,"setting") && strcmp(kind,"skill") && strcmp(kind,"role")) return COG_ERROR_INVALID_ARG;
    if ((!strcmp(kind,"setting") && !cog_proposal_setting_allowed(target)) ||
        (strcmp(kind,"setting") && !proposal_name_valid(target))) return COG_ERROR_DENIED;
    if (strnlen(value,PROPOSAL_SOURCE_MAX+1U)>PROPOSAL_SOURCE_MAX) return COG_ERROR_LIMIT;
    proposal_scope_files_t f;
    cog_result_t rc=proposal_open(scope,true,&f);
    unsigned char random[16]; char generated[33]={0};
    if (rc==COG_OK && RAND_bytes(random,sizeof(random))!=1) rc=COG_ERROR_IO;
    if (rc==COG_OK) for(size_t i=0;i<16;++i) snprintf(generated+2U*i,3,"%02x",(unsigned)random[i]);
    size_t total;
    if (rc==COG_OK) rc=scan(scope,&f,NULL,NULL,&total);
    if (rc==COG_OK && total>=PROPOSAL_PENDING_MAX) rc=COG_ERROR_LIMIT;
    if (rc==COG_OK) {
        struct stat st;
        char held[52];
        snprintf(held,sizeof(held),"%s%s",held_prefix,generated);
        if (fstatat(f.private_dir,generated,&st,AT_SYMLINK_NOFOLLOW)==0 || errno!=ENOENT ||
            fstatat(f.private_dir,held,&st,AT_SYMLINK_NOFOLLOW)==0 || errno!=ENOENT) rc=COG_ERROR_AGAIN;
    }
    cog_settings_t *editor=NULL;
    if (rc==COG_OK && strcmp(kind,"skill")) rc=open_editor(&f,generated,true,&editor);
    proposal_t p={.kind=kind,.target=target,.after=value,.id=generated,.scope=f.identity,.session=scope ? scope->session_id : NULL};
    proposal_base_t base={0};
    if (rc==COG_OK) rc=read_base(&f,&p,editor,&base);
    if (rc==COG_OK) rc=prepare(&p,editor);
    if (rc==COG_OK && !strcmp(kind,"setting")) rc=cog_settings_get(editor,target,&p.after);
    if (rc==COG_OK && base.before && !strcmp(base.before,p.after)) rc=COG_ERROR_INVALID_ARG;
    if (rc==COG_OK) {
        p.before=base.before; p.base=base.identity; p.binding=base.binding;
        rc=save_proposal(f.private_dir,&p);
    }
    if (editor) {
        cog_result_t reverted=cog_settings_revert(editor);
        if (rc==COG_OK && reverted!=COG_OK) rc=COG_ERROR_INDETERMINATE;
        cog_settings_close(editor);
    }
    free(base.before); proposal_close(&f);
    if (rc==COG_OK) memcpy(id,generated,sizeof(generated));
    return rc;
}

static bool unchanged(const proposal_t *p, const proposal_base_t *base)
{
    return !strcmp(p->binding,base->binding) && !strcmp(p->base,base->identity) && (p->before ? base->before && !strcmp(p->before,base->before) : !base->before);
}
static cog_result_t publish(const proposal_t *p, const proposal_scope_files_t *f,cog_settings_t *editor)
{
    cog_result_t rc=prepare(p,editor);
    if (rc!=COG_OK) return rc;
    /* Move out of the pending namespace before publication. A crash with an
     * ambiguous outcome thus cannot replay a change or silently approve it. */
    char held[52];
    snprintf(held,sizeof(held),"%s%s",held_prefix,p->id);
    if (renameat(f->private_dir,p->id,f->private_dir,held)) return COG_ERROR_IO;
    if (fsync(f->private_dir)) return COG_ERROR_INDETERMINATE;
    if (!strcmp(p->kind,"setting")) rc=cog_settings_commit(editor);
    else {
        int parent=-1;
        char leaf[96];
        char binding[128];
        bool flat;
        rc=source_binding(p,editor,binding,&flat);
        if (rc==COG_OK && strcmp(binding,p->binding)) rc=COG_ERROR_INVALID_STATE;
        if (rc==COG_OK) rc=proposal_source_parent(f,p->kind,p->target,flat,true,&parent,leaf);
        /* Workbench Files takes this same no-follow parent descriptor lock
         * across its final compare-and-replace. */
        if (rc==COG_OK && flock(parent,LOCK_EX)) rc=COG_ERROR_IO;
        if (rc==COG_OK) {
            char *current=NULL,identity[192]="missing"; size_t n;
            rc=proposal_read_file(parent,leaf,PROPOSAL_SOURCE_MAX,false,&current,&n,identity);
            free(current);
            if (rc==COG_ERROR_NOT_FOUND) rc=COG_OK;
            if (rc==COG_OK && strcmp(identity,p->base)) rc=COG_ERROR_INVALID_STATE;
            if (rc==COG_OK) rc=proposal_write_file(parent,leaf,p->after,strlen(p->after),p->before!=NULL);
        }
        if (parent>=0) close(parent);
    }
    if (rc==COG_OK) {
        if (unlinkat(f->private_dir,held,0) || fsync(f->private_dir)) return COG_ERROR_INDETERMINATE;
    } else if (rc!=COG_ERROR_INDETERMINATE) {
        if (renameat(f->private_dir,held,f->private_dir,p->id) || fsync(f->private_dir)) return COG_ERROR_INDETERMINATE;
    }
    return rc;
}
/* Read the original destination even when a role has since been remapped. */
static cog_result_t recovery_current(const proposal_scope_files_t *f,const proposal_t *p,
    proposal_base_t *base)
{
    if (!strcmp(p->kind,"setting")) {
        cog_settings_t *editor=NULL;
        cog_result_t rc=open_editor(f,p->id,false,&editor);
        if (rc==COG_OK) rc=read_base(f,p,editor,base);
        if (editor) cog_settings_close(editor);
        return rc;
    }
    char flat_binding[128];
    snprintf(flat_binding,sizeof(flat_binding),"registered:%s.md",p->target);
    bool flat=!strcmp(flat_binding,p->binding);
    int parent=-1;
    char leaf[96];
    size_t n;
    strcpy(base->identity,"missing");
    cog_result_t rc=proposal_source_parent(f,p->kind,p->target,flat,false,&parent,leaf);
    if (rc==COG_OK) rc=proposal_read_file(parent,leaf,PROPOSAL_SOURCE_MAX,false,&base->before,&n,base->identity);
    if (parent>=0) close(parent);
    return rc==COG_ERROR_NOT_FOUND ? COG_OK : rc;
}

/* A decision about a pending proposal cannot dismiss a recovery record. Bind
 * dismissal to the observed current value and file identity, including read
 * failure when the destination cannot be safely inspected. */
static cog_result_t recovery_token(proposal_t *p,const proposal_base_t *base,cog_result_t observed)
{
    char digest[65],material[384];
    const char *value=base->before ? base->before : "";
    cog_result_t rc=proposal_digest(value,strlen(value),digest);
    if (rc!=COG_OK) return rc;
    int n=snprintf(material,sizeof(material),"indeterminate/%s/%d/%d/%s/%s",
        p->token,(int)observed,base->before!=NULL,base->identity,digest);
    if (n<0 || (size_t)n>=sizeof(material)) return COG_ERROR_LIMIT;
    return proposal_digest(material,(size_t)n,p->token);
}

static cog_result_t review_one(const proposal_scope_files_t *f, const cog_proposal_scope_t *scope,
    const char *action, const char *id, const char *token, yyjson_mut_doc *result, yyjson_mut_val *out)
{
    proposal_t p={0};
    char held[52];
    snprintf(held,sizeof(held),"%s%s",held_prefix,id);
    cog_result_t rc=read_proposal(f->private_dir,held,&p);
    if (rc==COG_ERROR_NOT_FOUND) rc=read_proposal(f->private_dir,id,&p);
    const bool show=!strcmp(action,"show"), reject=!strcmp(action,"reject");
    if (rc==COG_OK && !same_scope(&p,scope,f)) rc=COG_ERROR_NOT_FOUND;
    cog_settings_t *editor=NULL;
    proposal_base_t base={0};
    bool available=false, stale=false;
    if (rc==COG_OK && p.held) {
        if (!show && !reject) rc=COG_ERROR_INDETERMINATE;
        else {
            cog_result_t observed=recovery_current(f,&p,&base);
            available=observed==COG_OK;
            stale=!available || strcmp(p.base,base.identity)!=0;
            rc=recovery_token(&p,&base,observed);
        }
    }
    if (rc==COG_OK && !show && strcmp(p.token,token)) rc=COG_ERROR_INVALID_STATE;
    if (rc==COG_OK && !p.held && !reject) {
        if (strcmp(p.kind,"skill")) rc=open_editor(f,p.id,false,&editor);
        if (rc==COG_OK) rc=read_base(f,&p,editor,&base);
        if (show && (rc==COG_ERROR_DENIED || rc==COG_ERROR_INVALID_ARG || rc==COG_ERROR_PROTOCOL ||
                rc==COG_ERROR_LIMIT || rc==COG_ERROR_INVALID_STATE)) {stale=true; rc=COG_OK;}
        else if (rc==COG_OK) stale=!unchanged(&p,&base);
    }
    if (rc==COG_OK && show) {
        if (!summary(result,out,&p) || !nullable(result,out,"before",p.before) ||
            !yyjson_mut_obj_add_strcpy(result,out,"after",p.after) ||
            !yyjson_mut_obj_add_strcpy(result,out,"token",p.token) ||
            !yyjson_mut_obj_add_bool(result,out,"stale",stale)) rc=COG_ERROR_NOMEM;
        if (rc==COG_OK && p.held && (!yyjson_mut_obj_add_bool(result,out,"current_available",available) ||
                !nullable(result,out,"current",available ? base.before : NULL))) rc=COG_ERROR_NOMEM;
        const char *source=strchr(p.binding,':');
        if (rc==COG_OK && source && !yyjson_mut_obj_add_strcpy(result,out,"source",source+1)) rc=COG_ERROR_NOMEM;
    } else if (rc==COG_OK) {
        if (!yyjson_mut_obj_add_strcpy(result,out,"id",id) ||
            !yyjson_mut_obj_add_str(result,out,"status",p.held?"dismissed":reject?"rejected":"applied")) rc=COG_ERROR_NOMEM;
        else if (reject) {
            if (unlinkat(f->private_dir,p.held ? held : id,0)) rc=COG_ERROR_IO;
            else if (fsync(f->private_dir)) rc=COG_ERROR_INDETERMINATE;
        } else if (stale) rc=COG_ERROR_INVALID_STATE;
        else rc=publish(&p,f,editor);
    }
    if (editor) {
        if (rc!=COG_ERROR_INDETERMINATE) (void)cog_settings_revert(editor);
        cog_settings_close(editor);
    }
    free(base.before); yyjson_doc_free(p.document);
    return rc;
}
cog_result_t cog_proposal_review(const cog_proposal_scope_t *scope,const char *action,
    const char *id,const char *token,FILE *output)
{
    if (!action || !output) return COG_ERROR_NULL_PTR;
    bool list=!strcmp(action,"list"), show=!strcmp(action,"show");
    if (!list && !show && strcmp(action,"apply") && strcmp(action,"reject")) return COG_ERROR_INVALID_ARG;
    if ((list ? id!=NULL : !is_hex(id,32U)) ||
        (list || show ? token!=NULL : !is_hex(token,64U))) return COG_ERROR_INVALID_ARG;
    proposal_scope_files_t f;
    cog_result_t rc=proposal_open(scope,false,&f);
    yyjson_mut_doc *result=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *out=yyjson_mut_obj(result);
    yyjson_mut_doc_set_root(result,out);
    if (rc==COG_OK && !out) rc=COG_ERROR_NOMEM;
    if (rc==COG_OK && list) {
        yyjson_mut_val *array=yyjson_mut_obj_add_arr(result,out,"proposals");
        size_t total;
        rc=array ? scan(scope,&f,result,array,&total) : COG_ERROR_NOMEM;
    } else if (rc==COG_OK) rc=review_one(&f,scope,action,id,token,result,out);
    if (rc==COG_OK) {
        size_t n;
        char *bytes=yyjson_mut_write(result,0,&n);
        if (!bytes) rc=COG_ERROR_NOMEM;
        else if (fwrite(bytes,1,n,output)!=n || fputc('\n',output)==EOF) rc=COG_ERROR_IO;
        if (rc!=COG_OK && !list && !show) rc=COG_ERROR_INDETERMINATE;
        free(bytes);
    }
    yyjson_mut_doc_free(result); proposal_close(&f);
    return rc;
}
