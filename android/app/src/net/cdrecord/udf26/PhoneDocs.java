package net.cdrecord.udf26;

import android.content.Context;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.webkit.MimeTypeMap;

import java.io.IOException;

/** Files and folders made in a folder of the phone the user picked (a document tree). */
final class PhoneDocs {
    private PhoneDocs() {}

    /** The folder a tree picked stands for. */
    static Uri top(Uri tree) {
        return DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
    }

    static Uri mkdir(Context c, Uri parent, String name) throws IOException {
        Uri u = DocumentsContract.createDocument(c.getContentResolver(), parent, DocumentsContract.Document.MIME_TYPE_DIR,
                                                 name);
        if (u == null)
            throw new IOException(c.getString(R.string.cannot_create, name));
        return u;
    }

    /** A new file NAME (its type from its extension, so the phone keeps the name as it is). */
    static Uri file(Context c, Uri parent, String name) throws IOException {
        int dot = name.lastIndexOf('.');
        String t = dot > 0 ? MimeTypeMap.getSingleton().getMimeTypeFromExtension(name.substring(dot + 1).toLowerCase())
                           : null;
        Uri u = DocumentsContract.createDocument(c.getContentResolver(), parent,
                                                 t != null ? t : "application/octet-stream", name);
        if (u == null)
            throw new IOException(c.getString(R.string.cannot_create, name));
        return u;
    }
}
