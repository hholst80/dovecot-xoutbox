/* SPDX-License-Identifier: MIT */
#include "imap-common.h"
#include "imap-feature.h"
#include "mail-storage-private.h"
#include "mail-storage-hooks.h"
#include "mail-namespace.h"
#include "istream.h"
#include "ostream.h"
#include "iostream-temp.h"
#include "program-client.h"
#include "str.h"
#include "seq-range-array.h"

#define OUTBOX "OUTBOX"

const char *xoutbox_plugin_version = DOVECOT_ABI_VERSION;
const char xoutbox_plugin_binary_dependency[] = "imap";

static struct module *plugin;
static imap_client_created_func_t *next_client;
static MODULE_CONTEXT_DEFINE_INIT(context_id, &mail_storage_module_register);
static MODULE_CONTEXT_DEFINE_INIT(sent_id, &mail_user_module_register);

/* Each IMAP connection has its own mail_user. Mark only the user whose
   ENABLE succeeded, even when several connections share a process. */
static bool enable_sent(struct client *client)
{
    if (!mail_user_is_plugin_loaded(client->user, plugin))
        return FALSE;
    const char *const *caps = t_strsplit_spaces(str_c(client->capability_string), " ");
    const char *sent = NULL;
    for (; *caps != NULL; ++caps) {
        if (strncasecmp(*caps, "XOUTBOXSENT=", 12) != 0)
            continue;
        if (sent != NULL)
            return FALSE;
        sent = *caps + 12;
    }
    if (sent == NULL || *sent == '\0' || strcasecmp(sent, OUTBOX) == 0)
        return FALSE;
    union mail_user_module_context *marker =
        p_new(client->user->pool, union mail_user_module_context, 1);
    MODULE_CONTEXT_SET_SELF(client->user, sent_id, marker);
    return TRUE;
}

struct pending {
    union mailbox_transaction_module_context module_ctx;
    struct istream *message;
};

static struct mailbox_vfuncs *parent(struct mailbox *box)
{
    union mailbox_module_context *ctx = MODULE_CONTEXT_REQUIRE(box, context_id);
    return &ctx->super;
}

static int reject(struct mailbox *box, const char *reason)
{
    mail_storage_set_error(box->storage, MAIL_ERROR_NOTPOSSIBLE, reason);
    return -1;
}

static bool command_is(const char *reason, const char *name)
{
    size_t n = strlen(name);
    return reason != NULL && strncasecmp(reason, name, n) == 0 &&
           (reason[n] == ' ' || reason[n] == '\0');
}

/* The destination mail expires before commit. Keep a private stream until
   the complete command has passed IMAP parsing and storage checks. */
static int stage(struct mailbox_transaction_context *t, struct mail *mail)
{
    struct pending *p = MODULE_CONTEXT(t, context_id);
    struct istream *in;
    struct ostream *out;
    string_t *prefix;

    if (!command_is(t->reason, "APPEND") && !command_is(t->reason, "COPY") &&
        !command_is(t->reason, "UID COPY"))
        return reject(t->box, "Use APPEND or COPY for OUTBOX");
    if (p != NULL)
        return reject(t->box, "Submit one message at a time");
    if (mail_get_stream(mail, NULL, NULL, &in) < 0)
        return reject(t->box, "Cannot read outgoing message");

    prefix = t_str_new(128);
    mail_user_set_get_temp_prefix(prefix, t->box->storage->user->set);
    out = iostream_temp_create(str_c(prefix), 0);
    if (o_stream_send_istream(out, in) != OSTREAM_SEND_ISTREAM_RESULT_FINISHED ||
        o_stream_finish(out) < 0) {
        o_stream_destroy(&out);
        return reject(t->box, "Cannot stage outgoing message");
    }
    p = i_new(struct pending, 1);
    p->message = iostream_temp_finish(&out, IO_BLOCK_SIZE);
    MODULE_CONTEXT_SET(t, context_id, p);
    return 0;
}

static int finish_save(struct mail_save_context *ctx)
{
    struct mailbox_transaction_context *t = ctx->transaction;
    struct mail *dest = ctx->dest_mail;
    bool via_copy = ctx->copying_via_save;

    if (parent(t->box)->save_finish(ctx) < 0)
        return -1;
    /* A backend may implement copy by calling save internally. */
    return via_copy ? 0 : stage(t, dest);
}

static int copy_message(struct mail_save_context *ctx, struct mail *source)
{
    struct mailbox_transaction_context *t = ctx->transaction;
    if (parent(t->box)->copy(ctx, source) < 0)
        return -1;
    return stage(t, source);
}

static void release_message(struct pending *p)
{
    if (p != NULL) {
        i_stream_unref(&p->message);
        i_free(p);
    }
}

static void rollback(struct mailbox_transaction_context *t)
{
    release_message(MODULE_CONTEXT(t, context_id));
    parent(t->box)->transaction_rollback(t);
}

static bool submit(struct mailbox *box, struct istream *message)
{
    uoff_t size;
    if (i_stream_get_size(message, TRUE, &size) != 1) {
        e_error(box->event, "xoutbox: cannot measure staged message");
        return FALSE;
    }
    const struct program_client_parameters params = {
        .input_idle_timeout_msecs = 30000
    };
    const char *args[] = { box->storage->user->username, NULL };
    struct program_client *pc = program_client_local_create(
        box->event, XOUTBOX_SUBMIT, args, &params);
    /* A pipe EOF alone does not distinguish success from a lost writer. */
    program_client_set_env(pc, "XOUTBOX_SIZE", t_strdup_printf("%"PRIuUOFF_T, size));
    program_client_set_env(pc, "XOUTBOXSENT",
                           MODULE_CONTEXT(box->storage->user, sent_id) ? "1" : "0");
    program_client_set_input(pc, message);
    enum program_client_exit_status status = program_client_run(pc);
    program_client_destroy(&pc);
    return status == PROGRAM_CLIENT_EXIT_STATUS_SUCCESS;
}

/* Use a separate view so the selected mailbox keeps its IMAP sequence
   numbers until normal synchronization. Never expunge by Message-ID. */
static bool remove_copy(struct mailbox *box,
                        const struct mail_transaction_commit_changes *changes)
{
    if (!array_is_created(&changes->saved_uids) ||
        array_count(&changes->saved_uids) != 1 || changes->uid_validity == 0)
        return FALSE;
    const struct seq_range *range = array_front(&changes->saved_uids);
    if (range->seq1 == 0 || range->seq1 != range->seq2)
        return FALSE;
    struct mailbox *out = mailbox_alloc(box->list, OUTBOX, 0);
    struct mailbox_status status;
    bool ok = FALSE;
    if (mailbox_open(out) == 0 &&
        mailbox_sync(out, MAILBOX_SYNC_FLAG_FULL_READ) == 0 &&
        mailbox_get_status(out, STATUS_UIDVALIDITY, &status) == 0 &&
        status.uidvalidity == changes->uid_validity) {
        struct mailbox_transaction_context *tx =
            mailbox_transaction_begin(out, 0, "XOUTBOXSENT cleanup");
        struct mail *mail = mail_alloc(tx, 0, NULL);
        if (mail_set_uid(mail, range->seq1))
            mail_expunge(mail);
        mail_free(&mail);
        ok = mailbox_transaction_commit(&tx) == 0;
    }
    mailbox_free(&out);
    return ok;
}

static int commit(struct mailbox_transaction_context *t,
                  struct mail_transaction_commit_changes *changes)
{
    struct pending *p = MODULE_CONTEXT(t, context_id);
    struct mailbox *box = t->box;
    struct mailbox_vfuncs *super = parent(box);

    if (p == NULL && t->save_count == 0)
        return super->transaction_commit(t, changes);
    if (p == NULL || t->save_count != 1 || !submit(box, p->message)) {
        rollback(t);
        return reject(box, "OUTBOX submission not confirmed");
    }
    release_message(p);
    bool cleanup = MODULE_CONTEXT(box->storage->user, sent_id) != NULL;
    if (cleanup)
        t->flags |= MAILBOX_TRANSACTION_FLAG_ASSIGN_UIDS;
    /* Acceptance cannot be rolled back if the storage commit fails. */
    if (super->transaction_commit(t, changes) < 0) {
        e_error(box->event, "xoutbox: storage commit failed after acceptance");
        return reject(box, "Message accepted but OUTBOX storage failed");
    }
    /* A successful helper has saved Sent or a durable recovery job.
       Cleanup failure must never turn acceptance into a retry. */
    if (cleanup && !remove_copy(box, changes))
        e_warning(box->event, "xoutbox: deferred OUTBOX cleanup to retention policy");
    return 0;
}

static void allocated(struct mailbox *box)
{
    struct mail_namespace *ns = mailbox_get_namespace(box);
    if (strcmp(box->vname, OUTBOX) != 0 ||
        ns->type != MAIL_NAMESPACE_TYPE_PRIVATE || ns->owner != ns->user)
        return;

    struct mailbox_vfuncs *v = box->vlast;
    union mailbox_module_context *ctx =
        p_new(box->pool, union mailbox_module_context, 1);
    ctx->super = *v;
    box->vlast = &ctx->super;
    MODULE_CONTEXT_SET_SELF(box, context_id, ctx);
    v->save_finish = finish_save;
    v->copy = copy_message;
    v->transaction_commit = commit;
    v->transaction_rollback = rollback;
}

static const struct mail_storage_hooks hooks = { .mailbox_allocated = allocated };

static void client_created(struct client **client)
{
    unsigned int idx;
    if (!imap_feature_lookup("XOUTBOXSENT", &idx))
        imap_feature_register("XOUTBOXSENT", 0, enable_sent);
    if (mail_user_is_plugin_loaded((*client)->user, plugin))
        client_add_capability(*client, "XOUTBOX=" OUTBOX);
    if (next_client != NULL)
        next_client(client);
}

void xoutbox_plugin_init(struct module *module)
{
    plugin = module;
    mail_storage_hooks_add(module, &hooks);
    next_client = imap_client_created_hook_set(client_created);
}

void xoutbox_plugin_deinit(void)
{
    imap_client_created_hook_set(next_client);
    mail_storage_hooks_remove(&hooks);
}
